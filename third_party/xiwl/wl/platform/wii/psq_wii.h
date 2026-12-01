// SPDX-License-Identifier: MIT
// The console's quantized paired-single loads as pieces of inline assembly: small integers read straight into the
// floating-point registers, two at a time, where GCC's conversion of an integer goes through memory (the 750 has no
// instruction from a GPR to an FPR: the integer is stored and loaded back as a float, and a load that matches a store
// still in the store queue waits for it, BM 3.3.5.2 p134). Rows of bytes or of little-endian int16 made into rows of
// four floats (a vertex's register): the loop skeletons, the constants' load and the conversions' steps as string
// literals for one asm statement each, registers by number (the assembler is not given -mregnames). Wii only.
//
// The rules relied on (Broadway RISC Microprocessor User's Manual, BM):
// - BM 2.3.4.3 "Paired Single Load and Store Instructions" (p106-107): a quantized load converts each integer to a
//   single as F = I * 2^-S (S the GQR's LD_SCALE): with S = 0 a byte's float is the byte, exactly. The quantizing
//   hardware assumes big-endian data, so a little-endian int16 is read as its two bytes and put together here.
// - BM 12, psq_l: types 4 and 6 (u8, s8) read one byte a value; W = 1 reads one value into ps0 and sets ps1 to 1.0.
// - BM 4.5.6 (p174, the note): a quantized load or store of type 4 to 7 never takes an alignment exception, one of
//   type 0 (floats) must be word aligned: the rows' bytes may lie anywhere, the floats stored are words.
// - BM 2.1.2.11 (p75-76, figure 2-18, tables 2-19 and 2-20): LD_TYPE 4 is u8. GQR6 is u8 with scale 0 for the whole
//   run and GQR0 0 (floats): platform.h's WL_GQR6_U8, set once before main (thread_wii.c) and written by nothing after
//   (libogc keeps no GQR1-7 with a thread, its FPU handler saves the FPRs whole with GQR0 forced 0; the DSI handler's
//   fast path is integer code, its slow path saves every FPR whole and sets no GQR; the recompiled title's code has no
//   paired singles). Nothing here sets a GQR: setting one around a use and putting it back is what platform.h's rule
//   ended (a thread preempted between the two could resume with another's value). The exception: the translation
//   route's A/B switch "gqrsaveold" (xbox/gpu nv2a_gx.c) leaves GQR6 0 between uses, which breaks every user of it.
// - BM 2.2.3 (p81-83): stfd and lfd keep ps0 alone. A pair lives only inside one asm statement, in f0-f13 (volatile
//   registers: no prologue saves them with stfd), all fourteen in its clobbers (WL_PSQ_CLOBBERS).
// - BM 1.2.2.4 (p28): FPU instructions go through its reservation station and its three stages in program order, three
//   cycles from one to a dependent one: a chain of dependent ps_ instructions stalls whatever follows it, so the
//   conversions' steps are given one instruction a macro, for two rows' chains to be interleaved.
// - The Chapter 12 entries of ps_merge00, ps_merge01, ps_merge11, ps_mul, ps_madds1, ps_sum0, ps_sub and ps_sel (the
//   operands in the order frD, frA, frC, frB: ps_sel D, A, C, B is D = A >= 0 ? C : B, a NaN B).
//
// Every value made here is exact or rounded once as the C expression it stands for: a byte's float is exact, an
// int16's is (256 h + l, both bytes' exact floats, and the sign's correction are exact in a single), a product by a
// scale is one ps_mul (fmuls's rounding, under the FPSCR's RN as GCC's own code), so a row is the same to the bit as the
// C that reads its bytes one by one.
#pragma once

#if defined(__wii__)

// GQR6: u8 loads, scale 0 (platform.h WL_GQR6_U8)
#define WL_PSQ_GQR_U8 "6"

// The registers every statement built from these may write: f0-f13, CTR, CR0, and memory (the rows read, the floats
// stored)
#define WL_PSQ_CLOBBERS                                                                                                \
    "fr0", "fr1", "fr2", "fr3", "fr4", "fr5", "fr6", "fr7", "fr8", "fr9", "fr10", "fr11", "fr12", "fr13", "ctr",       \
        "cr0", "memory"

// ---- Steps (one instruction each; registers and displacements as strings) -----------------------------------------

// fd = (the byte at d(ra), the next one), exact
#define WL_PSQ_U8X2(fd, d, ra) "psq_l " fd ", " d "(" ra "), 0, " WL_PSQ_GQR_U8 "\n\t"
// fd = (the byte at d(ra), 1.0)
#define WL_PSQ_U8X1(fd, d, ra) "psq_l " fd ", " d "(" ra "), 1, " WL_PSQ_GQR_U8 "\n\t"
// fd = fa * fc, each half rounded once
#define WL_PSQ_MUL(fd, fa, fc) "ps_mul " fd ", " fa ", " fc "\n\t"
// fd = (fa's ps0, fb's ps1)
#define WL_PSQ_MERGE01(fd, fa, fb) "ps_merge01 " fd ", " fa ", " fb "\n\t"

// Two little-endian int16 at d(ra) into fd as exact floats, ft and fu scratch, k = (1, 256): A to E make the unsigned
// values u = 256 h + l (0 to 65535), then FIX_A to FIX_C the signed ones
#define WL_PSQ_LE16X2_A(fu, d, ra) "psq_l " fu ", " d "(" ra "), 0, " WL_PSQ_GQR_U8 "\n\t"   // (l0, h0)
#define WL_PSQ_LE16X2_B(ft, d, ra) "psq_l " ft ", " d "+2(" ra "), 0, " WL_PSQ_GQR_U8 "\n\t" // (l1, h1)
#define WL_PSQ_LE16X2_C(fd, fu, ft) "ps_merge00 " fd ", " fu ", " ft "\n\t"                   // (l0, l1)
#define WL_PSQ_LE16X2_D(ft, fu) "ps_merge11 " ft ", " fu ", " ft "\n\t"                       // (h0, h1)
#define WL_PSQ_LE16X2_E(fd, ft, k) "ps_madds1 " fd ", " ft ", " k ", " fd "\n\t"              // h 256 + l

// One little-endian int16 at d(ra) into fd's ps0 as an exact float, fc's ps1 into fd's ps1 (0 or 1 for a register's
// next component), fu scratch, k = (1, 256): A to C make (u, fc's ps1), then FIX_A to FIX_C as for two
#define WL_PSQ_LE16X1_A(fu, d, ra) "psq_l " fu ", " d "(" ra "), 0, " WL_PSQ_GQR_U8 "\n\t" // (l, h)
#define WL_PSQ_LE16X1_B(fu, k) "ps_mul " fu ", " fu ", " k "\n\t"                          // (l, 256 h)
#define WL_PSQ_LE16X1_C(fd, fu, fc) "ps_sum0 " fd ", " fu ", " fc ", " fu "\n\t"           // (l + 256 h, fc's ps1)

// u (0 to 65535, exact) in fd to the int16 it holds: u - 65536 where u >= 32768. k32 = (32768, 32768), k65 = (65536,
// 65536); ft and fu scratch. (A ps1 below 32768, such as WL_PSQ_LE16X1's 0 or 1, is left as it is)
#define WL_PSQ_FIX_A(ft, fd, k32) "ps_sub " ft ", " fd ", " k32 "\n\t" // u - 32768: >= 0 for a negative int16
#define WL_PSQ_FIX_B(fu, fd, k65) "ps_sub " fu ", " fd ", " k65 "\n\t" // u - 65536
#define WL_PSQ_FIX_C(fd, ft, fu) "ps_sel " fd ", " ft ", " fu ", " fd "\n\t"

// fd at least -1 (C's r < -1 ? -1 : r for each half; km1 = (-1, -1), ft scratch): fd + 1 (exact in sign) >= 0 keeps it
#define WL_PSQ_CLAMP_A(ft, fd, km1) "ps_sub " ft ", " fd ", " km1 "\n\t"
#define WL_PSQ_CLAMP_B(fd, ft, km1) "ps_sel " fd ", " ft ", " fd ", " km1 "\n\t"

// The steps above in order, for a row converted alone
#define WL_PSQ_LE16X2(fd, ft, fu, d, ra, k, k32, k65)                                                                 \
    WL_PSQ_LE16X2_A(fu, d, ra) WL_PSQ_LE16X2_B(ft, d, ra) WL_PSQ_LE16X2_C(fd, fu, ft) WL_PSQ_LE16X2_D(ft, fu)          \
        WL_PSQ_LE16X2_E(fd, ft, k) WL_PSQ_FIX_A(ft, fd, k32) WL_PSQ_FIX_B(fu, fd, k65) WL_PSQ_FIX_C(fd, ft, fu)
#define WL_PSQ_LE16X1(fd, ft, fu, d, ra, fc, k, k32, k65)                                                             \
    WL_PSQ_LE16X1_A(fu, d, ra) WL_PSQ_LE16X1_B(fu, k) WL_PSQ_LE16X1_C(fd, fu, fc) WL_PSQ_FIX_A(ft, fd, k32)            \
        WL_PSQ_FIX_B(fu, fd, k65) WL_PSQ_FIX_C(fd, ft, fu)

// ---- The statement's frame -----------------------------------------------------------------------------------------

// f6 to f13 = the eight pairs at %[k] (8-byte aligned floats), the constants a conversion reads
#define WL_PSQ_K8                                                                                                      \
    "psq_l 6, 0(%[k]), 0, 0\n\t"                                                                                       \
    "psq_l 7, 8(%[k]), 0, 0\n\t"                                                                                       \
    "psq_l 8, 16(%[k]), 0, 0\n\t"                                                                                      \
    "psq_l 9, 24(%[k]), 0, 0\n\t"                                                                                      \
    "psq_l 10, 32(%[k]), 0, 0\n\t"                                                                                     \
    "psq_l 11, 40(%[k]), 0, 0\n\t"                                                                                     \
    "psq_l 12, 48(%[k]), 0, 0\n\t"                                                                                     \
    "psq_l 13, 56(%[k]), 0, 0\n\t"

// %[m] rows (at least 1) of bytes from %[a] on, %[s] apart: `body` makes the row at %[a] into the pairs lo (x, y) and
// hi (z, w), stored at %[o] and %[o] + 8, the outputs %[os] (an immediate) apart
#define WL_PSQ_ROWS1_SEQ(body, lo, hi)                                                                                 \
    "mtctr %[m]\n"                                                                                                     \
    "1:\n\t" body "add %[a], %[a], %[s]\n\t"                                                                           \
    "psq_st " lo ", 0(%[o]), 0, 0\n\t"                                                                                 \
    "psq_st " hi ", 8(%[o]), 0, 0\n\t"                                                                                 \
    "addi %[o], %[o], %[os]\n\t"                                                                                       \
    "bdnz 1b"

// the same for rows at %[p] + (%[ix][i] - %[f]) * %[s] (the product's low word, as C's 32-bit size_t), %[a] scratch
#define WL_PSQ_ROWS1_IDX(body, lo, hi)                                                                                 \
    "mtctr %[m]\n"                                                                                                     \
    "1:\n\t"                                                                                                           \
    "lwz %[a], 0(%[ix])\n\t"                                                                                           \
    "addi %[ix], %[ix], 4\n\t"                                                                                         \
    "subf %[a], %[f], %[a]\n\t"                                                                                        \
    "mullw %[a], %[a], %[s]\n\t"                                                                                       \
    "add %[a], %[a], %[p]\n\t" body "psq_st " lo ", 0(%[o]), 0, 0\n\t"                                                 \
    "psq_st " hi ", 8(%[o]), 0, 0\n\t"                                                                                 \
    "addi %[o], %[o], %[os]\n\t"                                                                                       \
    "bdnz 1b"

// Two rows a turn, %[a] and %[b] (scratch): `body2` makes them into lo, hi and lo2, hi2 (their steps interleaved: two
// chains for the in-order FPU); an odd last row by `body1` into lo and hi. %[n] scratch; %[os2] = 2 %[os], %[os8] =
// %[os] + 8 (immediates)
#define WL_PSQ_ROWS2_SEQ(body2, lo, hi, lo2, hi2, body1)                                                               \
    "srwi. %[n], %[m], 1\n\t"                                                                                          \
    "beq 2f\n\t"                                                                                                       \
    "mtctr %[n]\n"                                                                                                     \
    "1:\n\t"                                                                                                           \
    "add %[b], %[a], %[s]\n\t" body2 "add %[a], %[b], %[s]\n\t"                                                        \
    "psq_st " lo ", 0(%[o]), 0, 0\n\t"                                                                                 \
    "psq_st " hi ", 8(%[o]), 0, 0\n\t"                                                                                 \
    "psq_st " lo2 ", %[os](%[o]), 0, 0\n\t"                                                                            \
    "psq_st " hi2 ", %[os8](%[o]), 0, 0\n\t"                                                                           \
    "addi %[o], %[o], %[os2]\n\t"                                                                                      \
    "bdnz 1b\n"                                                                                                        \
    "2:\n\t"                                                                                                           \
    "andi. %[n], %[m], 1\n\t"                                                                                          \
    "beq 3f\n\t" body1 "psq_st " lo ", 0(%[o]), 0, 0\n\t"                                                              \
    "psq_st " hi ", 8(%[o]), 0, 0\n"                                                                                   \
    "3:"

#define WL_PSQ_ROWS2_IDX(body2, lo, hi, lo2, hi2, body1)                                                               \
    "srwi. %[n], %[m], 1\n\t"                                                                                          \
    "beq 2f\n\t"                                                                                                       \
    "mtctr %[n]\n"                                                                                                     \
    "1:\n\t"                                                                                                           \
    "lwz %[a], 0(%[ix])\n\t"                                                                                           \
    "lwz %[b], 4(%[ix])\n\t"                                                                                           \
    "addi %[ix], %[ix], 8\n\t"                                                                                         \
    "subf %[a], %[f], %[a]\n\t"                                                                                        \
    "subf %[b], %[f], %[b]\n\t"                                                                                        \
    "mullw %[a], %[a], %[s]\n\t"                                                                                       \
    "mullw %[b], %[b], %[s]\n\t"                                                                                       \
    "add %[a], %[a], %[p]\n\t"                                                                                         \
    "add %[b], %[b], %[p]\n\t" body2 "psq_st " lo ", 0(%[o]), 0, 0\n\t"                                                \
    "psq_st " hi ", 8(%[o]), 0, 0\n\t"                                                                                 \
    "psq_st " lo2 ", %[os](%[o]), 0, 0\n\t"                                                                            \
    "psq_st " hi2 ", %[os8](%[o]), 0, 0\n\t"                                                                           \
    "addi %[o], %[o], %[os2]\n\t"                                                                                      \
    "bdnz 1b\n"                                                                                                        \
    "2:\n\t"                                                                                                           \
    "andi. %[n], %[m], 1\n\t"                                                                                          \
    "beq 3f\n\t"                                                                                                       \
    "lwz %[a], 0(%[ix])\n\t"                                                                                           \
    "subf %[a], %[f], %[a]\n\t"                                                                                        \
    "mullw %[a], %[a], %[s]\n\t"                                                                                       \
    "add %[a], %[a], %[p]\n\t" body1 "psq_st " lo ", 0(%[o]), 0, 0\n\t"                                                \
    "psq_st " hi ", 8(%[o]), 0, 0\n"                                                                                   \
    "3:"

#endif
