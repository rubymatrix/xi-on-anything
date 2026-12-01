/*
 * build.h for wii_gxchars_test.c: the addresses host/gxchars.c reads, in the
 * test's own guest memory. Function addresses are keys the test's stand-ins
 * answer to.
 */
#pragma once
#define FFXI_BUILD "gxchars-test"
#define FFXI_WRAP_MESH_DRAW 0x1002a000u
#define FFXI_SCENE_SKIN_FORCE 0xE0000u
#define FFXI_SCENE_PALETTE 0xE0010u
#define FFXI_SCENE_BONES 0xE0020u
/*
 * stage B (FFXI_GX_CHARS=2): the walk's addresses, the test's own
 * (recomp/meta/wii.json's chars_b_* and scene_* for a build)
 */
#define FFXI_SCENE_DEV 0xE1000u
#define FFXI_SCENE_TINT 0xE1004u
#define FFXI_SCENE_ACTOR_LIGHTS 0xE1100u /* (4 lights, 0x68 each) */
#define FFXI_SCENE_ACTOR_AMBIENT 0xE1300u
#define FFXI_SCENE_SHINE 0xE1008u
#define FFXI_SCENE_SHADOW_MODE 0xE100cu
#define FFXI_SCENE_ENV_TEX 0xE1010u
#define FFXI_SCENE_TEX_MGR 0xE1014u
#define FFXI_SCENE_TEX_FIND 0x1003af10u
#define FFXI_SCENE_LIGHT_FACTOR 0x1000be50u
#define FFXI_CHARS_B_VS 0xE1400u
#define FFXI_CHARS_B_SKIN_PALETTE 0xE1404u
#define FFXI_CHARS_B_SKIN_COUNTS 0xE1408u
#define FFXI_CHARS_B_SKIN_WEIGHTED 0xE140cu
#define FFXI_CHARS_B_SKIN_DESC 0xE1410u
#define FFXI_CHARS_B_TEX0 0xE1414u
#define FFXI_CHARS_B_TEX1 0xE1418u
#define FFXI_CHARS_B_STREAMS 0xE1420u
#define FFXI_CHARS_B_STRIDES 0xE1430u
#define FFXI_CHARS_B_PRIMS 0xE1440u
#define FFXI_CHARS_B_DRAWS 0xE1444u
#define FFXI_CHARS_B_LIGHT_COPY 0xE1500u
#define FFXI_CHARS_B_ENV_XF 0xE1580u
#define FFXI_CHARS_B_REFLECT_XF 0xE15c0u
#define FFXI_CHARS_B_REFLECT_TEX 0xE1448u
#define FFXI_CHARS_B_SHINE_TEX 0xE144cu
#define FFXI_CHARS_B_PROJECT 0xE1450u
#define FFXI_CHARS_B_SHADOW_DIST 0xE1454u
#define FFXI_CHARS_B_SHADOW_FAR 0xE1458u
#define FFXI_CHARS_B_COLOR 0xE145cu
#define FFXI_CHARS_B_HALF 0xE1460u
/* (f_1000ca00: the test's guest_thiscall answers g_double) */
#define FFXI_CHARS_B_DOUBLE 0x1000ca00u
/*
 * the silhouette pass's Begin and End (f_10033800, f_10033a70: the test's
 * guest_thiscall models them)
 */
#define FFXI_CHARS_B_SIL_BEGIN 0x10033800u
#define FFXI_CHARS_B_SIL_END 0x10033a70u
