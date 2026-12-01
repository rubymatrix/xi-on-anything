/*
 * SPDX-License-Identifier: MIT
 * The resident loader's way back. MEM2 at 0x93370000-0x933d0000 holds a copy
 * of the loader's own DOL. The loader also puts its own reload stub at
 * 0x80001800, where the Homebrew Channel's stub was, and keeps a copy of that
 * one here.
 *
 * A program's exit, a crash reload (libogc's __reload) and the watchdog all
 * jump to that stub. It starts the loader again, which reloads IOS, brings
 * the network up and waits for the next program. Pressing reset while it
 * waits puts the Homebrew Channel's stub back and returns to it.
 *
 * A program started while the area holds a loader keeps MEM2's arena below
 * it from main's first line, because Bluetooth carves its buffers from the
 * arena's top.
 *
 * The magic is 'XIRT'. The legacy loader writes 'T5RT' into the same area,
 * which is kept out of the arena too.
 *
 * Another program writes this memory, so reads go through xi_return_read
 * and the compiler cannot cache or drop them.
 */
#pragma once
#include <stdint.h>

/* Ends below IOS's IPC buffer at 0x933e0000. */
#define XI_RETURN_AT 0x93370000u
#define XI_RETURN_BYTES 0x00060000u
#define XI_RETURN_MAGIC 0x58495254u /* 'XIRT' */
#define XI_RETURN_MAGIC_LEGACY 0x54355254u /* 'T5RT' */
/* libogc's exit and __reload jump here. */
#define XI_RETURN_STUB 0x80001800u
/* Up to the exception table's globals at 0x80003000. */
#define XI_RETURN_STUB_BYTES 0x1800u
/* The loader's own command line, for its argument block. */
#define XI_RETURN_LINE_AT (XI_RETURN_AT + 0x1900u)
#define XI_RETURN_LINE_BYTES 0x200u
#define XI_RETURN_DOL_AT (XI_RETURN_AT + 0x2000u)
#define XI_RETURN_DOL_ROOM (XI_RETURN_BYTES - 0x2000u)
#define XI_RETURN_PORT 7779u /* default port */

struct XiReturnArea {
	uint32_t magic; /* XI_RETURN_MAGIC while the area holds a loader */
	uint32_t dol_size; /* bytes of its DOL at XI_RETURN_DOL_AT */
	/* CRC-32 as sent, before the copy's argument block is filled in */
	uint32_t dol_crc;
	uint32_t hbc_saved; /* 1: hbc_stub holds the Homebrew Channel's stub */
	uint32_t port; /* the port the loader waits on */
	/* programs started since the Homebrew Channel started the loader */
	uint32_t runs;
	/*
	 * CRC-32 of the copy as it is now, argument block included. Checked
	 * before a "HAVE", so an area whose header survived but whose bytes
	 * did not is sent again.
	 */
	uint32_t copy_crc;
	uint32_t pad;
	uint8_t hbc_stub[XI_RETURN_STUB_BYTES]; /* at +0x20 */
};

static inline uint32_t xi_return_read(const uint32_t *p)
{
	return __atomic_load_n(p, __ATOMIC_RELAXED);
}

static inline struct XiReturnArea *xi_return_area(void)
{
	return (struct XiReturnArea *)(uintptr_t)XI_RETURN_AT;
}

static inline int xi_return_area_valid(void)
{
	const struct XiReturnArea *a = xi_return_area();
	uint32_t size = xi_return_read(&a->dol_size);

	return xi_return_read(&a->magic) == XI_RETURN_MAGIC && size >= 0x100u &&
	       size <= XI_RETURN_DOL_ROOM;
}

/* A current or legacy loader in the area. Either is kept out of the arena. */
static inline int xi_return_area_held(void)
{
	const struct XiReturnArea *a = xi_return_area();
	uint32_t magic = xi_return_read(&a->magic);
	uint32_t size = xi_return_read(&a->dol_size);

	return (magic == XI_RETURN_MAGIC || magic == XI_RETURN_MAGIC_LEGACY) &&
	       size >= 0x100u && size <= XI_RETURN_DOL_ROOM;
}

/*
 * The stub at 0x80001800 is a resident loader's: "STUBHAXX" after the first
 * word, then a return magic.
 */
static inline int xi_return_stub_is_loader(void)
{
	const uint32_t *s = (const uint32_t *)(uintptr_t)XI_RETURN_STUB;
	uint32_t magic = xi_return_read(&s[3]);

	return xi_return_read(&s[1]) == 0x53545542u &&
	       xi_return_read(&s[2]) == 0x48415858u &&
	       (magic == XI_RETURN_MAGIC || magic == XI_RETURN_MAGIC_LEGACY);
}
