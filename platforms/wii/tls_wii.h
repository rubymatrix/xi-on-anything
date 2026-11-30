/* Thread-local storage on the Wii. See tls_wii.c and tls.ld. */
#pragma once

/*
 * Gives the calling thread its own copy of the program's thread-locals and
 * points r2 at it. Every thread that runs the port's code calls this first.
 * Returns 1 on success.
 */
int xi_tls_thread_init(void);
/* Frees that copy at the thread's end. No thread-local is read after. */
void xi_tls_thread_exit(void);

/* Bounds of the TLS image and of .sdata2, from the linker script. */
extern char __xi_tdata_start[], __xi_tdata_end[];
extern char __xi_tbss_start[], __xi_tbss_end[];
extern char __SDATA2_START__[], __xi_sdata2_end[];
