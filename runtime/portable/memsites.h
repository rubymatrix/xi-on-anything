/*
 * Who uses the guest's memory: touched guest bytes by the game code that
 * allocated them. Off unless FFXI_MEM_SITES names a report file. Then:
 *
 * - every VirtualAlloc reservation and every heap block (HeapAlloc,
 *   HeapReAlloc, GlobalAlloc) is tagged with its site: the first few of the
 *   game's return addresses on the guest stack at the call. The immediate
 *   one is usually the CRT's malloc, so the chain is kept;
 * - the runtime's own reservations (the images, thread stacks, file
 *   mappings) carry a label instead;
 * - every 15 s at a Present, the touched pages are attributed: a
 *   reservation's to its owner, a heap page's to the blocks on it, byte for
 *   byte. When the touched total has grown by 1 MB, the report is rewritten.
 *
 * The report is the peak's: sites by touched bytes, then the labels, then
 * the heap's slack. It needs mincore, so it works on desktop Linux only;
 * elsewhere, the Wii included, it does nothing.
 */
#pragma once

#include <stdint.h>

#include "guest.h"

/* FFXI_MEM_SITES is set. */
extern int memsites_on;

/* Around a shim that allocates for the guest: the site comes from g's stack. */
void memsites_enter(Guest *g);
void memsites_leave(void);
/* Around the runtime's own allocations: their name in the report. */
void memsites_label(const char *label);

/* From gwin.c. */
void memsites_reserved(uint32_t addr, uint32_t size, int heap_internal);
void memsites_released(uint32_t addr);
void memsites_block(uint32_t p, uint32_t size);
void memsites_unblock(uint32_t p);

/* From host64 at every Present. */
void memsites_frame(void);
