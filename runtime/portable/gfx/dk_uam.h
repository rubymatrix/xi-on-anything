/* uam, the deko3d shader compiler, for the deko3d back end (dk_uam.c). */
#pragma once
#include <stddef.h>

/*
 * Compiles one stage's GLSL (vertex if vertex is 1, else fragment) to DKSH.
 * *dksh is malloc'd and *size bytes long. *log gets uam's messages (malloc'd),
 * or NULL when there are none. Returns 1 on success. Not thread safe: one
 * compile at a time.
 */
int dk_uam_compile(int vertex, const char *glsl, void **dksh, size_t *size,
		   char **log);
