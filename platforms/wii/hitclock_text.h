/*
 * (tools/wii_hitclock_text.py, from the build's ELF) each hit clock part's path
 * in text: bytes, functions (the closure), then the roots' and their direct
 * callees', in wii/xiwl wl/platform/hitclock.h's WlHitclockPart order. Made
 * again after a change on the path; a stale table only mislabels the [hitclock]
 * lines' sizes
 */
#pragma once
static const WlHitclockText g_hitclock_text[WL_HC_PARTS] = {
	{ 119788u, 274u, 55608u, 81u }, /* zone */
	{ 7724u, 22u, 3324u, 9u }, /* zone.front */
	{ 7436u, 13u, 3268u, 7u }, /* zone.way */
	{ 10956u, 17u, 7228u, 12u }, /* zone.tail */
	{ 5744u, 10u, 2016u, 5u }, /* zone.tail.lights */
	{ 90852u, 227u, 28732u, 46u }, /* zone.run */
	{ 3684u, 4u, 956u, 2u }, /* zone.run.lskey */
	{ 53544u, 133u, 21300u, 31u }, /* zone.dev */
	{ 9728u, 29u, 4488u, 19u }, /* zone.dev.light */
	{ 9772u, 21u, 4272u, 5u }, /* zone.note */
	{ 119156u, 276u, 55496u, 86u }, /* chars */
	{ 34584u, 53u, 26844u, 34u }, /* chars.front */
	{ 8596u, 14u, 3504u, 6u }, /* chars.front.lkey */
	{ 90244u, 233u, 28168u, 52u }, /* chars.run */
	{ 53688u, 140u, 19960u, 35u }, /* chars.dev */
	{ 11092u, 31u, 5852u, 21u }, /* chars.dev.light */
	{ 5252u, 15u, 3392u, 5u }, /* chars.note */
	{ 379540u, 623u, 51868u, 48u }, /* ui */
	{ 159248u, 367u, 15036u, 33u }, /* ui.in */
	{ 171280u, 325u, 21380u, 21u }, /* ui.recipe */
	{ 27396u, 101u, 3856u, 10u }, /* ui.out */
	{ 320764u, 600u, 68164u, 141u }, /* zgx */
	{ 229156u, 358u, 47524u, 34u }, /* zgx.make */
	{ 12u, 1u, 12u, 1u }, /* zgx.words */
	{ 356u, 3u, 356u, 3u }, /* zgx.zone */
	{ 400u, 1u, 400u, 1u }, /* zgx.box */
	{ 101012u, 219u, 1656u, 5u }, /* zgx.tex */
	{ 9144u, 22u, 3800u, 14u }, /* zgx.class */
	{ 1900u, 6u, 1044u, 4u }, /* zgx.set */
	{ 91492u, 153u, 33424u, 29u }, /* zgx.lmake */
	{ 1276u, 4u, 420u, 2u }, /* zgx.recipe */
	{ 132u, 2u, 132u, 2u }, /* zgx.list */
	{ 35856u, 101u, 7100u, 10u }, /* zgx.apply */
	{ 104348u, 171u, 10336u, 16u }, /* zgx.bind */
	{ 8176u, 16u, 4272u, 10u }, /* zgx.xf */
	{ 10244u, 31u, 3880u, 13u }, /* zgx.lights */
	{ 6176u, 16u, 1320u, 7u }, /* zgx.fog */
	{ 13708u, 39u, 13024u, 35u }, /* zgx.call */
	{ 30092u, 110u, 1616u, 5u }, /* zgx.books */
	{ 8204u, 14u, 4236u, 9u }, /* zgx.lmake.set */
	{ 55756u, 33u, 22144u, 9u }, /* zgx.lmake.dev */
	{ 5284u, 26u, 3028u, 22u }, /* zgx.call.state */
	{ 2456u, 5u, 2456u, 5u }, /* zgx.call.gx */
	{ 43688u, 178u, 4900u, 18u }, /* zgx.inst */
	{ 520u, 5u, 520u, 5u }, /* zgx.inst.lamps */
	{ 30016u, 109u, 2292u, 6u }, /* zgx.inst.world */
	{ 1616u, 3u, 1616u, 3u }, /* zgx.inst.key */
	{ 2992u, 5u, 264u, 3u }, /* zgx.inst.box */
	{ 195804u, 447u, 24292u, 34u }, /* zgx.in */
	{ 66424u, 192u, 14952u, 18u }, /* zgx.out */
	{ 65136u, 176u, 31648u, 48u }, /* zgx.tail */
	{ 4060u, 8u, 928u, 3u }, /* zgx.tail.dev */
	{ 308u, 3u, 308u, 3u }, /* probe */
};
