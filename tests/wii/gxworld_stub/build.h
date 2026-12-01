/*
 * tests/wii/wii_gxworld_test.c's build.h for host/gxworld.c (tools/build_wii.py
 * gxworld-test): the addresses it reads as a build's (meta/builds.json's
 * lod_pick, scene_*, chars_b_double and zone_sun_copy), in the test's own guest
 * memory
 */
#pragma once
#define FFXI_BUILD "gxworld-test"
#define FFXI_HOOK_LOD_PICK 0x1017e16cu
#define FFXI_SCENE_DEV \
	0x80000u /* (the device wrapper's pointer: [FFXI_SCENE_DEV] -> DEV) */
#define FFXI_SCENE_LIGHT_FACTOR 0x1000be50u
#define FFXI_SCENE_FOG 0x1018a6f0u
#define FFXI_SCENE_SUN 0x1018a270u
#define FFXI_SCENE_SUN_PAIR 0x1018a140u
#define FFXI_SCENE_AMBIENT 0x1018a3d0u
#define FFXI_SCENE_ZBIAS_BLEND 0x80010u
#define FFXI_SCENE_ZBIAS_OPAQUE 0x80014u
#define FFXI_SCENE_ZONE_DRAW 0x1017df90u
#define FFXI_SCENE_ZONE_DRAW_END 0x1017f3f0u
/* the test's guest_thiscall answers g_double for it */
#define FFXI_CHARS_B_DOUBLE 0x1000ca00u
#define FFXI_ZONE_SUN_COPY 0x80100u
