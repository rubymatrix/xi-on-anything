/*
 * SPDX-License-Identifier: MIT
 * Crash capture for unhandled exceptions, through libogc's panic hook. The
 * registers are stored and flushed before unwinding a possibly damaged
 * stack. Needs no IOS, no stream thread and no locks.
 */
#pragma once
#include <string.h>
#include <ogc/cache.h>
#include <tuxedo/ppc/exception.h>
#include "wl/platform/backtrace.h"
#include "loader/crash_record.h"

static PPCExcptPanicFn xi_previous_panic;

static void xi_capture_panic(unsigned int exid, PPCContext *ctx)
{
	struct XiCrashRecord *r = xi_crash_record();

	PPCExcptCurPanicFn = xi_previous_panic;
	r->exception = exid;
	r->pc = ctx->pc;
	r->lr = ctx->lr;
	r->msr = ctx->msr;
	r->cr = ctx->cr;
	r->ctr = ctx->ctr;
	r->xer = ctx->xer;
	__asm__ volatile("mfspr %0,19" : "=r"(r->dar));
	__asm__ volatile("mfspr %0,18" : "=r"(r->dsisr));
	for (unsigned int i = 0; i < 32; ++i)
		r->gpr[i] = ctx->gpr[i];
	DCFlushRange((void *)r, sizeof(*r));
	r->magic = XI_CRASH_MAGIC;
	DCFlushRange((void *)r, 32);

	uint32_t callers[16];
	unsigned int n =
		wl_platform_backtrace_from(ctx->gpr[1], ctx->lr, callers, 16);
	for (unsigned int i = 0; i < n; ++i)
		r->callers[i] = callers[i];
	DCFlushRange((void *)r->callers, sizeof(r->callers));
	r->count = n;
	DCFlushRange((void *)&r->count, sizeof(r->count));
	if (xi_previous_panic)
		xi_previous_panic(exid, ctx);
}

static void xi_arm_crash_capture(int argc, char **argv)
{
	const char *key = NULL;

	for (int i = 0; i < argc; ++i)
		if (argv[i] && strncmp(argv[i], "crashkey=", 9) == 0)
			key = argv[i] + 9;
	if (!key || strlen(key) != 32 || !xi_return_area_valid() ||
	    !xi_return_stub_is_loader())
		return;
	uint8_t bytes[16] = { 0 };

	for (unsigned int i = 0; i < 32; ++i) {
		unsigned int c = (unsigned char)key[i];

		if (c >= '0' && c <= '9')
			c -= '0';
		else if (c >= 'a' && c <= 'f')
			c = c - 'a' + 10;
		else
			return;
		bytes[i / 2] = bytes[i / 2] * 16u + c;
	}
	struct XiCrashRecord *r = xi_crash_record();

	memset((void *)r, 0, sizeof(*r));
	memcpy((void *)r->key, bytes, sizeof(bytes));
	DCFlushRange((void *)r, sizeof(*r));
	xi_previous_panic = PPCExcptCurPanicFn;
	PPCExcptCurPanicFn = xi_capture_panic;
}
