/*
 * SPDX-License-Identifier: MIT
 * One postmortem in the unused space between the loader's command line and its
 * DOL. The wire format is the Wii's native big endian. The first 20 bytes also
 * form the request.
 */
#pragma once
#include "return_area.h"

#define XI_CRASH_AT (XI_RETURN_AT + 0x1b00u)
#define XI_CRASH_MAGIC 0x58435231u /* XCR1 */
struct XiCrashRecord {
	uint32_t magic;
	uint8_t key[16];
	uint32_t exception, pc, lr, msr, cr, ctr, xer, dar, dsisr;
	uint32_t gpr[32], count, callers[16];
};

_Static_assert(sizeof(struct XiCrashRecord) == 252, "XCR1 wire layout");
_Static_assert(XI_RETURN_LINE_AT + XI_RETURN_LINE_BYTES <= XI_CRASH_AT &&
		       XI_CRASH_AT + sizeof(struct XiCrashRecord) <=
			       XI_RETURN_DOL_AT,
	       "crash record overlaps return data");

/*
 * The loader reads the record after a reload, so every write to it must be
 * flushed from the data cache (DCFlushRange) before it counts.
 */
static inline struct XiCrashRecord *xi_crash_record(void)
{
	return (struct XiCrashRecord *)(uintptr_t)XI_CRASH_AT;
}
