#!/usr/bin/env python3
"""The text a hit clock hit touches, from the Wii game's ELF.

  python3 tools/wii_hitclock_text.py [build/wii/xi-on-anything.elf]
      [--header platforms/wii/hitclock_text.h] [--list]

The hit clock (XI_WII_HITCLOCK=1, third_party/xiwl's wl/platform/hitclock.h)
times parts of a zone draw, a character draw, the native UI and the native
zone. For each part this finds its roots (the functions named below; an
inlined one has no symbol and counts in its caller) and the static call
graph's closure from them. The graph is every bl, and every b out of a
function's own range, decoded from the ELF. Calls through pointers are the
roots' own. Functions a drawn hit does not run (COLD: refusals, dry checks,
logs, the allocator and such) stop the walk.

It prints each part's functions and bytes. --header writes the C table that
main_wii.c gives wl_hitclock_init, in hitclock.h's part order, so that the
[hitclock] lines carry the sizes: build, run this on the ELF, build again.
Only main_wii.c is compiled again, and no function's size moves. --list
prints each part's functions with their sizes, the cold ones marked.

The closure is an upper bound of what one hit runs, since a branch not taken
still has its callee in the graph; the roots' own bytes are a lower one.
"""
import argparse
import re
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# The parts' roots. A parent part's roots include its children's.
Z_FRONT = ['z4h_front']
Z_WAY = ['z4h_way_find', 'native_of', 'native_of_lean', 'zp_get', 'zp_tgen']
Z_LIGHTS = ['zq_lights', 'fill_lights']
Z_LSKEY = ['zone4_lskey']
Z_DLIGHT = [
    'z4_light_find', 'wl_gx_direct_lighting_normal', 'wl_gx_direct_lighting',
    'd3d8_ff_normal_rows', 'wl_gx_direct_material', 'd3d8_ff_eye_flip'
]
Z_DEV = ['wl_d3d8_pkt_draw']
Z_RUN = ['z4h_pkt_run', 'zpkt_draw'] + Z_DEV
Z_TAIL = [
    'z4h_tail_pkt', 'z4h_values', 'game_shadow_hidden', 'z4h_scene',
    'z4h_targets', 'zq_pass'
] + Z_LIGHTS
Z_NOTE = ['z4h_menus_note', 'z4h_probe_note', 'z4h_note']
ZONE = ['d3d8_host_zone4_way', 'zone4_way_body'
       ] + Z_FRONT + Z_WAY + Z_TAIL + Z_RUN + Z_NOTE
C_LKEY = [
    'cq_lkey', 'cq_lkey_make', 'cpkt_set_half_fn', 'wl_d3d8_cpkt_set_half'
]
C_FRONT = [
    'chars_group_body', 'cq_gate', 'cq_vword', 'cq_rset', 'zq_pass', 'z4h_wv',
    'cq_lights', 'cpkt_head_fn', 'cpkt_head', 'game_shadow_hidden',
    'z4h_menus_ok', 'scene_hoist_x', 'apply_targets', 'zp_get', 'zp_tgen'
] + C_LKEY
C_DLIGHT = [
    'cpkt_set_find', 'wl_gx_direct_lighting_normal', 'wl_gx_direct_lighting',
    'd3d8_ff_normal_rows', 'wl_gx_direct_material', 'd3d8_ff_eye_flip'
]
C_DEV = ['wl_d3d8_cpkt_draw']
C_RUN = ['cpkt_run_fn', 'cpkt_draw', 'native_commit'] + C_DEV
C_NOTE = ['cq_note']
CHARS = ['d3d8_chars_group'] + C_FRONT + C_RUN + C_NOTE
# The native UI (runtime/portable/gfx/gx_nui.c): a quad, the way in, a recipe
# made, the way out.
U_IN = [
    'nui_open', 'd3d8_nui_open', 'nui_base_id', 'gfx_gx_nui_view',
    'wl_d3d8_nui_view', 'gxn_unknown', 'gxn_view_id'
]
U_REC = [
    'nui_make', 'd3d8_nui_recipe', 'gfx_gx_nui_recipe', 'wl_d3d8_nui_recipe',
    'gxn_recipe_seal', 'gxn_cache_add'
]
UI = [
    'nui_draw', 'nui_quad', 'gxn_cache_find', 'gxn_view', 'gxn_apply',
    'gxn_map_note', 'd3d8_nui_texture', 'gfx_gx_nui_texture', 'gfx_gx_nui_half',
    'wl_d3d8_nui_texture', 'wl_d3d8_nui_bind', 'd3d8_nui_inset',
    'wl_d3d8_nui_quad', 'gfx_gx_nui_device'
]
U_OUT = [
    'nui_close', 'nui_closed', 'nui_settle_field', 'd3d8_nui_books',
    'gfx_gx_nui_leave', 'wl_d3d8_nui_leave'
]
# The native zone (host/zonegx.inc): a submesh and its parts (none nests in
# another), a make, an instance's head and its parts, the ways in and out,
# and the rest of a lent instance.
G_MAKE = [
    'd3d8_zgx_make', 'gfx_gx_zgx_make', 'wl_d3d8_zgx_make', 'gxn_recipe_seal',
    'gxn_cache_add', 'zg_set_put', 'zg_rec_of'
]
G_WORDS = ['d3d8_zgx_live']
G_ZONE = ['d3d8_zgx_zone', 'd3d8_zgx_zone_of']
G_BOX = ['box_outside']
G_TEX = ['d3d8_zgx_tex', 'gfx_gx_nui_texture']
G_CLASS = [
    'zg_class', 'wl_d3d8_zgx_class', 'zg_class_kept', 'zg_env',
    'wl_d3d8_zgx_class_again', 'wl_d3d8_zgx_class_env'
]
G_SET = [
    'zg_set_find', 'zg_set_find_x', 'd3d8_ff_half_holds',
    'wl_d3d8_zgx_half_holds'
]
G_LMSET = ['set_lighting']
G_LMDEV = ['wl_d3d8_zgx_lmake']
G_LMAKE = ['d3d8_zgx_lmake', 'gfx_gx_zgx_lmake', 'zg_set_put'
          ] + G_LMSET + G_LMDEV
G_REC = ['gxn_cache_find']
G_LIST = ['gfx_gx_zgx_list']
G_APPLY = ['gxn_apply']
G_BIND = [
    'wl_d3d8_zgx_touch', 'wl_d3d8_nui_bind', 'gfx_gx_nui_texture',
    'wl_d3d8_zgx_bind_send', 'wl_d3d8_zgx_bind_keep', 'd3d8_texture_bind_given',
    'd3d8_texture_sampler_of_stage'
]
G_XF = ['wl_gx_direct_position_matrix', 'wl_gx_direct_projection']
G_LIGHTS = [
    'wl_d3d8_zgx_lights', 'wl_gx_direct_material', 'wl_d3d8_zgx_normal_rows',
    'wl_gx_direct_lighting_normal_rows'
]
G_FOG = ['wl_d3d8_zgx_fog', 'wl_d3d8_zgx_fog_set', 'd3d8_zgx_fog_color']
G_CSTATE = [
    'wl_gx_wii_hang_event', 'wl_tev_maps_follow', 'wl_gx_wii_token_due',
    'wl_gx_flush_wii_safe', 'wl_gx_flush_wii_take', 'GX_TexModeSync',
    'send_tex_arrays'
]
G_CGX = [
    'wl_gpu_buffer_sync', '__wrap_GX_CallDispList', 'GX_CallDispList',
    '__GX_SetDirtyState'
]
G_CALL = ['wl_gx_direct_list_call', 'wl_gx_direct_list_call_zgx'
         ] + G_CSTATE + G_CGX
G_BOOKS = [
    'wl_d3d8_zgx_counts', 'd3d8_zgx_owe_mark', 'd3d8_zgx_book', 'd3d8_zgx_half'
]
ZGX = (['zg_instance'] + G_WORDS + G_ZONE + G_BOX + G_TEX + G_CLASS + G_SET +
       G_REC + G_LIST + G_APPLY + G_BIND + G_XF + G_LIGHTS + G_FOG + G_CALL +
       G_BOOKS)
G_ILAMPS = [
    'd3d8_zgx_self', 'd3d8_zgx_books_flush', 'd3d8_zgx_shaders_held',
    'd3d8_zgx_fog_values', 'set_light', 'light_words'
]
G_IWORLD = ['d3d8_zgx_owed_block', 'd3d8_zgx_owed', 'd3d8_zgx_owe_mark']
G_IKEY = ['light_words', 'd3d8_zgx_lights_key', 'd3d8_zgx_lights_key_seeded']
G_IBOX = ['d3d8_zgx_wv', 'box_inside']
G_INST = ['zg_model', 'wf_frame'] + G_ILAMPS + G_IWORLD + G_IKEY + G_IBOX
G_IN = [
    'zg_take', 'd3d8_zgx_open', 'zgx_pass_id', 'gfx_gx_zgx_view',
    'wl_d3d8_zgx_view', 'gxn_unknown', 'd3d8_zgx_fog_values',
    'd3d8_zgx_view_seed'
]
G_OUT = [
    'd3d8_zgx_close', 'zgx_close_now', 'zgx_books_flush_now', 'zgx_books_batch',
    'zgx_settle', 'gfx_gx_zgx_leave', 'gfx_gx_zgx_books', 'wl_d3d8_zgx_leave'
]
G_TDEV = ['dev_draw']
G_TAIL = [
    'zg_tail_x', 'd3d8_host_zone4_way', 'zone4_way_body',
    'd3d8_zone4_model_find', 'box_once', 'set_light_once'
] + G_TDEV
PARTS = [
    ('zone', ZONE),
    ('zone.front', Z_FRONT),
    ('zone.way', ['zone4_way_body'] + Z_WAY),
    ('zone.tail', Z_TAIL),
    ('zone.tail.lights', Z_LIGHTS),
    ('zone.run', Z_RUN),
    ('zone.run.lskey', Z_LSKEY),
    ('zone.dev', Z_DEV),
    ('zone.dev.light', Z_DLIGHT),
    ('zone.note', Z_NOTE),
    ('chars', CHARS),
    ('chars.front', C_FRONT),
    ('chars.front.lkey', C_LKEY),
    ('chars.run', C_RUN),
    ('chars.dev', C_DEV),
    ('chars.dev.light', C_DLIGHT),
    ('chars.note', C_NOTE),
    ('ui', UI),
    ('ui.in', U_IN),
    ('ui.recipe', U_REC),
    ('ui.out', U_OUT),
    ('zgx', ZGX),
    ('zgx.make', G_MAKE),
    ('zgx.words', G_WORDS),
    ('zgx.zone', G_ZONE),
    ('zgx.box', G_BOX),
    ('zgx.tex', G_TEX),
    ('zgx.class', G_CLASS),
    ('zgx.set', G_SET),
    ('zgx.lmake', G_LMAKE),
    ('zgx.recipe', G_REC),
    ('zgx.list', G_LIST),
    ('zgx.apply', G_APPLY),
    ('zgx.bind', G_BIND),
    ('zgx.xf', G_XF),
    ('zgx.lights', G_LIGHTS),
    ('zgx.fog', G_FOG),
    ('zgx.call', G_CALL),
    ('zgx.books', G_BOOKS),
    ('zgx.lmake.set', G_LMSET),
    ('zgx.lmake.dev', G_LMDEV),
    ('zgx.call.state', G_CSTATE),
    ('zgx.call.gx', G_CGX),
    ('zgx.inst', G_INST),
    ('zgx.inst.lamps', G_ILAMPS),
    ('zgx.inst.world', G_IWORLD),
    ('zgx.inst.key', G_IKEY),
    ('zgx.inst.box', G_IBOX),
    ('zgx.in', G_IN),
    ('zgx.out', G_OUT),
    ('zgx.tail', G_TAIL),
    ('zgx.tail.dev', G_TDEV),
    ('probe', ['wl_hitclock_begin_slow', 'wl_hitclock_end_slow']),
]
# What a drawn hit does not run, by name: the walk stops there.
COLD = re.compile(
    r'refuse|dry|trace|_log|log_|logf|printf|puts|putchar|fwrite|malloc|'
    r'calloc|realloc|^free$|_free_r|^d3d8_nui_fallback$|^nui_set_old$|'
    r'abort|assert|panic|fail|census|snap|whole|capture|getenv|'
    r'native_group$|host_draw$|zone4_draw$|^z4h_tail$|way_run|z4_replay|'
    r'pkt_enter|pkt_exit|_exit$|pkt_guard|held_forget|_arm|taken|'
    r'zseg_forget|zd_settle|zq_exit|z4h_refuse|_flush|world_time|'
    r'texture_upload|_report|warn|hitclock|crash|backtrace|^__assert|'
    r'^_sbrk|^sbrk|_init$|_hook$|'
    # State changes and modes off by default: a light set made at the run,
    # a target switch, the GX recorder, the ledger, a draw sync, libm's.
    r'light_made|pkt_iset|pkt_set_made|take_efb|target_use|target_be_copy|'
    r'target_depth|recorder|record_pump|ledger|draw_sync|wait_token|cosf$|'
    r'sinf$|powf$|sqrtf$|ieee754|kernel_')
CLONE = re.compile(r'^(.*?)(\.(isra|constprop|part|cold|lto_priv)\.\d+)+$')


def tool(name):
    """devkitPPC's tool, else the host's (an LLVM nm reads any ELF)."""
    sys.path.insert(0, str(ROOT / 'tools'))
    import wii_toolchain as tc  # pylint: disable=import-outside-toplevel
    return tc.tool(name) if tc.DKP else name


def symbols(elf):
    """The ELF's functions: {name: [(addr, size)]} and {addr: (name, size)}."""
    out = subprocess.run([tool('nm'), '-S', '--defined-only',
                          str(elf)],
                         capture_output=True,
                         text=True,
                         check=True).stdout
    by_name, by_addr = {}, {}
    for line in out.splitlines():
        f = line.split()
        if len(f) != 4 or f[2] not in 'tTwW':
            continue
        addr, size, name = int(f[0], 16), int(f[1], 16), f[3]
        if not size:
            continue
        by_name.setdefault(name, []).append((addr, size))
        base = CLONE.match(name)
        if base:
            by_name.setdefault(base.group(1), []).append((addr, size))
        by_addr.setdefault(addr, (name, size))
    return by_name, by_addr


class Image:
    """The ELF's code sections, read by address."""

    def __init__(self, elf):
        b = Path(elf).read_bytes()
        if b[:4] != b'\x7fELF' or b[4] != 1 or b[5] != 2:
            raise SystemExit(f'{elf}: not a 32-bit big-endian ELF')
        shoff = struct.unpack_from('>I', b, 32)[0]
        shentsize, shnum = struct.unpack_from('>HH', b, 46)
        self.b, self.secs = b, []
        for i in range(shnum):
            _, typ, flags, addr, off, size = struct.unpack_from(
                '>IIIIII', b, shoff + i * shentsize)
            if flags & 0x4 and typ != 8 and size:  # code, not empty
                self.secs.append((addr, off, size))

    def words(self, addr, size):
        for a, off, sz in self.secs:
            if a <= addr and addr + size <= a + sz:
                return struct.unpack_from(f'>{size // 4}I', self.b,
                                          off + addr - a)
        return ()


def callees(img, addr, size):
    """The targets of bl, and of b leaving [addr, addr + size)."""
    out = set()
    for i, w in enumerate(img.words(addr, size)):
        if (w >> 26) != 18 or (w & 2):
            continue
        li = w & 0x03FFFFFC
        if li & 0x02000000:
            li -= 0x04000000
        pc = addr + 4 * i
        t = (pc + li) & 0xFFFFFFFF
        if (w & 1) or not addr <= t < addr + size:
            out.add(t)
    return out


def closure(roots, by_name, by_addr, img, depth=None):
    """The functions reachable from roots, at most depth calls down."""
    seen, cold, missing = {}, {}, []
    todo = []
    for r in roots:
        if r not in by_name:
            missing.append(r)  # inlined: its code is its caller's
            continue
        for a, _ in by_name[r]:
            todo.append((a, 0))
    while todo:
        a, d = todo.pop()
        if a in seen or a in cold or a not in by_addr:
            continue
        name, size = by_addr[a]
        base = CLONE.match(name)
        if COLD.search(base.group(1) if base else name) and name not in roots:
            cold[a] = (name, size)
            continue
        seen[a] = (name, size)
        if depth is None or d < depth:
            todo.extend((c, d + 1) for c in callees(img, a, size))
    return seen, cold, missing


def main():
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('elf',
                    nargs='?',
                    default=str(ROOT / 'build/wii/xi-on-anything.elf'))
    ap.add_argument('--header',
                    help='write the C table (platforms/wii/hitclock_text.h)')
    ap.add_argument('--list',
                    action='store_true',
                    help='list the functions of each part')
    a = ap.parse_args()
    by_name, by_addr = symbols(a.elf)
    img = Image(a.elf)
    rows = []
    for name, roots in PARTS:
        seen, cold, missing = closure(roots, by_name, by_addr, img)
        own = sum(s for r in roots if r in by_name for _, s in by_name[r][:1])
        total = sum(s for _, s in seen.values())
        near, _, _ = closure(roots, by_name, by_addr, img, 1)
        rows.append((name, len(seen), total, len(near),
                     sum(s for _, s in near.values())))
        inlined = ('; inlined (no symbol): ' +
                   ' '.join(missing) if missing else '')
        print(f'{name:18} {len(seen):4} functions {total:7} bytes in the '
              f'closure; roots and their callees {len(near)} functions '
              f'{rows[-1][4]} bytes; roots {own} bytes{inlined}')
        if a.list:
            for n, s in sorted(seen.values(), key=lambda v: -v[1]):
                print(f'    {s:6}  {n}')
            for n, s in sorted(cold.values(), key=lambda v: -v[1]):
                print(f'    {s:6}  {n}  (cold: not followed)')
    if a.header:
        lines = [
            '/*',
            ' * The text of each hit clock part: the bytes and functions of',
            ' * the closure, then of the roots and their direct callees. Made',
            ' * by tools/wii_hitclock_text.py from the ELF of the build. A',
            ' * stale table only mislabels the sizes in the [hitclock] lines.',
            ' */',
            '#pragma once',
            'static const WlHitclockText g_hitclock_text[WL_HC_PARTS] = {',
        ]
        lines += [
            f'\t{{ {b}u, {n}u, {nb}u, {nn}u }}, /* {name} */'
            for name, n, b, nn, nb in rows
        ]
        lines += ['};', '']
        Path(a.header).write_text('\n'.join(lines), encoding='utf-8')
        print('wrote', a.header)


if __name__ == '__main__':
    main()
