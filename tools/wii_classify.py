#!/usr/bin/env python3
"""Files a crowd frame's profile samples by chain: ms a frame per chain.

  python3 tools/wii_classify.py <dir> <run> <frames> [raw] [-v] [--hz N]
  python3 tools/wii_classify.py --selftest

Reads a profile's folded stacks: <dir>/<run>.pk, a pickle of {stack tuple:
samples}, or with raw <dir>/<run>.folded. Each stack is filed under the
innermost function it holds that names a chain (an anchor), so a stack cut
at the profile's depth is still filed when an anchor survives. The anchors
include the native zone and skin functions, whose names differ from the
game's. A sample is 1000 / --hz ms (default 500 Hz). -v also lists each
chain's hottest leaves. --selftest checks the anchors on a few stacks.
"""
import argparse
import collections
import pickle
import re
import sys

TRAMP = {
    'rt_call_indirect', 'thunk_dispatch', 'rt_lookup_any', 'rt_call', 'call'
}
MATH = re.compile(r'sqrt|__ieee754|fcom|fstsw|fixuns|^trunc|cosf|sinf|__kernel|'
                  r'floor|ceil|atan|fpu|x87|fdiv|fild|fist|_restgpr|_savegpr|'
                  r'_restfpr|_savefpr|^f_1031326c')
MEM = re.compile(r'memfast|memset|memcpy|memmove|memcmp|strlen|strcmp')
DXT = ('wl_xbox_dxt_to_cmpr', 'wl_xbox_dxt_alpha_i4', 'make.constprop.0',
       'wl_xbox_dxt_to_rgba8')
UI_ROOTS = ('f_10160c70', 'f_10160fd0', 'f_10118c60')
ZONE_WALKS = ('f_1017df90', 'f_1017de80', 'f_1017cae0', 'f_1017a100',
              'f_10183180')
DEVICE_DRAWS = ('f_1000cd00', 'f_1000cc00', 'IDirect3DDevice8_DrawPrimitive',
                'IDirect3DDevice8_DrawPrimitiveUP',
                'IDirect3DDevice8_DrawIndexedPrimitive')
UNATTRIBUTED = 'unattributed (stack cut, no anchor): '


def kind(f):
    """What a leaf function is: idle, pager, math, guest, tramp, mem, host."""
    if f == 'KThreadIdleMain':
        return 'idle'
    if f.startswith('xi_mmu') or f == 'data_fault':
        return 'pager'
    if MATH.search(f):
        return 'math'
    if f.startswith('f_') or f.startswith('ffxi_'):
        return 'guest'
    if f in TRAMP:
        return 'tramp'
    if MEM.search(f):
        return 'mem'
    return 'host'


def _anchor(s, i):
    """The chain of the function at s[i], or None if it is no anchor."""
    # pylint: disable=too-many-return-statements
    f = s[i]
    up = s[:i]
    if f in DXT:
        return 'texture conversion (DXT -> CMPR/I4), wherever it runs'
    if f.startswith('ui_batch_flush') and not any(x in s for x in UI_ROOTS):
        return 'UI batch flush charged to a world draw'
    if f in ('f_1002a140', 'f_1002c2d0_body'):
        # Posing: drawn under KzObject::Draw, hidden when OnDraw calls it.
        if 'f_1002b6e0' in up:
            return 'posing, drawn actors (f_1002a140 under KzObject::Draw)'
        if 'f_100cbde0' in up:
            return 'posing, hidden actors (OnDraw hidden path)'
        return 'posing, caller unknown'
    if f in ('f_10033da0', 'f_101865b0', 'f_10187270', 'f_10186260',
             'f_101865b0_body'):
        return 'ground shadow (f_10033da0 -> f_101865b0)'
    if f in ('gxc_skin', 'gxc_skin_scalar') or f.startswith('skin_ps'):
        return 'chars: gxc_skin (native skin)'
    # The effects' element meshes and the sky's draws go through the zone's
    # wrapper and zone_draw_state but are never zone draws.
    if f in ('f_1000cb20', 'zone_draw_state') and any(
            x in up for x in ('f_10184d30', 'f_10043f40')):
        return ('effects/sky: element meshes and MMD draws (f_10184d30, '
                'f_10043f40) through the zone wrapper')
    if f in ('lod_pick', 'gxworld_pick', 'zone_draw_state') or (
            f == 'body' and any(x in s for x in ('gxworld_pick', 'lod_pick'))):
        return 'zone: pick/body and state (gxworld, zone_draw_state)'
    if f == 'f_1000cb20':
        if any(x in up for x in ZONE_WALKS):
            return ('zone: DrawPrimitive and the device below (f_1000cb20 -> '
                    'd3d8 -> GX)')
        return ('DrawPrimitive wrapper f_1000cb20, caller not a zone walk '
                '(not zone)')
    if f in ('f_1002dc10', 'f_1002a000_body'):
        return ('chars: stage A leftovers (f_1002dc10, the player '
                'silhouette)')
    if f in ('b_walk.isra.0', 'd3d8_native_group'):
        return ('chars: stage B walk + group draw (b_walk -> '
                'd3d8_native_group -> gfx_draw)')
    if f in ('gxchars_mesh_draw', 'mesh_draw', 'f_1002c360', 'f_1002a3b0'):
        return 'chars: mesh_draw glue'
    if f == 'f_1017df90':
        rest = s[i + 1:]
        if 'f_1000cb20' in rest or 'IDirect3DDevice8_DrawPrimitive' in rest:
            return ('zone: DrawPrimitive and the device below (f_1000cb20 -> '
                    'd3d8 -> GX)')
        return 'zone: DrawBGModel guest + its other device calls'
    if f in ZONE_WALKS[1:]:
        return 'zone: KO_BgDraw / VisibleCheck walk'
    return _anchor_other(f)


def _anchor_other(f):
    """The chains named by one function alone."""
    names = {
        'f_1002b6e0': 'KzObject::Draw other',
        'f_100cbde0': 'OnDraw other (CalcLightMatrix, LookAt, probe)',
        'f_100c63d0': 'OnMove f_100c63d0',
        'f_100a4ed0': 'OnMove f_100c63d0',
        'f_100817f0': 'names OnDrawName',
        'f_100d0510': 'names OnDrawName',
        'f_10055620': 'effects f_10055620',
        'f_10075000': 'other tasks (SysIdle executor)',
        'f_10011a00': 'MainFlow other',
    }
    if f in UI_ROOTS:
        return 'UI f_10160c70/f_10160fd0'
    return names.get(f)


def chain_of(s):
    """The chain a stack (a tuple, outermost first) is filed under."""
    if 'KThreadIdleMain' in s:
        return 'idle (KThreadIdleMain)'
    if 'data_fault' in s or 'xi_mmu_slow' in s:
        return 'pager (data faults)'
    for i in range(len(s) - 1, -1, -1):
        c = _anchor(s, i)
        if c:
            return c
    if s and s[0] == 'call':
        return 'frame loop outside MainFlow'
    # A stack cut above any anchor, rooted at a device call: counted apart.
    if any(x in s[:6] for x in DEVICE_DRAWS):
        return 'device draws, caller cut by the profile depth'
    if s and s[0] in ('gfx_present', 'scene_note'):
        return 'present / scene_note, cut'
    return UNATTRIBUTED + (s[0] if s else '?')


def selftest():
    cases = (
        (('call', 'f_1017df90', 'lod_pick'), 'zone'),
        (('call', 'f_1002dc10', 'gxc_skin_scalar'), 'chars'),
        (('call', 'f_10033da0', 'f_101865b0_body'), 'ground shadow'),
        (('call', 'f_1017df90', 'f_1000cb20'), 'zone'),
        (('call', 'f_10184d30', 'f_1000cb20'), 'effects/sky'),
        (('call', 'f_1000cb20'), 'not zone'),
        (('call', 'f_10184d30', 'zone_draw_state'), 'effects/sky'),
        (('call', 'x', 'skin_ps.constprop.0'), 'chars'),
        (('call', 'gxworld_pick', 'body'), 'zone'),
        (('call', 'zone_draw_state'), 'zone'),
    )
    for s, want in cases:
        got = chain_of(s)
        if want not in got:
            raise SystemExit(f'wii_classify selftest: {s} -> {got}')
    print('wii_classify selftest ok')


def load(folder, run, raw):
    """{stack tuple: samples} from the run's .folded or .pk file."""
    base = folder.rstrip('/') + '/' + run
    if not raw:
        with open(base + '.pk', 'rb') as f:
            return pickle.load(f)
    st = {}
    with open(base + '.folded', encoding='utf-8') as f:
        for line in f:
            s, c = line.rsplit(' ', 1)
            key = tuple(s.split(';'))
            st[key] = st.get(key, 0) + int(c)
    return st


def report(st, run, frames, ms, verbose):
    ch = collections.Counter()
    kinds = collections.defaultdict(collections.Counter)
    leaves = collections.defaultdict(collections.Counter)
    tot = 0
    for s, m in st.items():
        c = chain_of(s)
        ch[c] += m
        tot += m
        kinds[c][kind(s[-1])] += m
        leaves[c][s[-1]] += m
    un = sum(v for k, v in ch.items() if k.startswith('unattributed'))
    print(f'{run}: {tot} samples, {frames} frames, {tot * ms:.1f} ms a '
          f'frame; unattributed {un * ms:.1f}')
    agg = collections.Counter()
    for k, v in ch.items():
        agg['unattributed' if k.startswith('unattributed') else k] += v
    for c, v in agg.most_common():
        kk = collections.Counter()
        for k2 in ch:
            if (k2.startswith('unattributed') and
                    c == 'unattributed') or k2 == c:
                kk.update(kinds[k2])
        by_kind = ', '.join(f'{a} {b * ms:.1f}' for a, b in kk.most_common())
        print(f'{v * ms:7.1f}  {c}   [{by_kind}]')
    if not verbose:
        return
    for c, v in agg.most_common():
        if c == 'unattributed':
            roots = ', '.join(f'{k[len(UNATTRIBUTED):]} {x * ms:.1f}'
                              for k, x in ch.most_common()
                              if k.startswith('unattributed'))
            print('  unattributed roots:', roots[:400])
            continue
        print(f'  {c}: ' + '; '.join(
            f'{a} {b * ms:.1f}' for a, b in leaves[c].most_common(10)))


def main():
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('dir', nargs='?', help='the folder of the profile files')
    ap.add_argument('run', nargs='?', help='the run, the files\' stem')
    ap.add_argument('frames',
                    nargs='?',
                    type=float,
                    help='frames the profile covers')
    ap.add_argument('raw', nargs='?', help='read <run>.folded, not <run>.pk')
    ap.add_argument('-v',
                    action='store_true',
                    dest='verbose',
                    help='each chain\'s hottest leaves')
    ap.add_argument('--hz',
                    type=float,
                    default=500.0,
                    help='samples a second (default 500)')
    ap.add_argument('--selftest', action='store_true')
    a = ap.parse_args()
    if a.selftest:
        selftest()
        return 0
    if a.frames is None:
        ap.error('dir, run and frames are needed')
    st = load(a.dir, a.run, a.raw is not None)
    report(st, a.run, a.frames, (1000.0 / a.hz) / a.frames, a.verbose)
    return 0


if __name__ == '__main__':
    sys.exit(main())
