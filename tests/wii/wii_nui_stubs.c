/*
 * nui-test's stand-ins: what gfx_gx.c takes from the Wii's own files and the
 * console's GX recorder (platforms/wii/heap_watch.c, app_wii.c,
 * wl/platform/wii/gx_record_wii.c), which host tests do not link.
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "app_wii.h"
#include "heap_watch.h"
#include "wl/base/base.h"
#include "wl/platform/gx_record.h"

void xi_heap_room(struct XiHeapRoom *r)
{
	memset(r, 0, sizeof(*r));
}

void *xi_mem1_take(uint32_t bytes, uint32_t keep)
{
	(void)bytes;
	(void)keep;
	return NULL;
}

void wl_gx_record_arm(void)
{
}

bool wl_gx_record_armed(void)
{
	return false;
}

WlResult wl_gx_record_request(const char *path, const char *info)
{
	(void)path;
	(void)info;
	return WL_ERR_STATE;
}

bool wl_gx_record_busy(void)
{
	return false;
}

uint32_t wl_gx_record_written(void)
{
	return 0;
}

void xi_wii_send_file(const char *path, const char *name)
{
	(void)path;
	(void)name;
}

void xi_wii_screen_release(void)
{
}
