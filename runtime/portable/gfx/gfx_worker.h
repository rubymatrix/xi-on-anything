#pragma once
#ifdef __cplusplus
extern "C" {
#endif
/*
 * Must run before the Android SDL or native entry point returns. Drains queued
 * work, joins the thread and restores direct calls. If the opt-in mailbox is
 * on, retires its bounded transfers first.
 */
void gfx_worker_shutdown(void);
#ifdef __cplusplus
}
#endif
