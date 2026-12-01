/*
 * host/kzpose_core.c again, with every guest read and write going through
 * host/kzpose.c's recording hooks: the inputs FFXI_KZPOSE_DUMP records for
 * tests/wii/kzpose_test.c. Desktop builds only.
 */
#include "build.h"

#if defined(FFXI_WRAP_KZ_POSE) && defined(FFXI_KZ_BONES) &&         \
	defined(FFXI_KZ_STATIC_INIT) && defined(FFXI_KZ_D_ZERO) &&  \
	defined(FFXI_KZ_RES_MGR) && defined(FFXI_KZ_LOOKAT_REST) && \
	defined(FFXI_KZ_QUE_CALC) && !defined(FFXI_WII)
#define KZPOSE_TRACE 1
#include "kzpose_core.c"
#endif
