#!/usr/bin/env python3
"""The translation's code working sets, and the hot set the Wii keeps resident.

  python3 tools/wii_hotset.py --sets generated/runs/codesets/sets.txt
      --host build/host64-codesets [--budget-mb 10]
      [--out build/wii/hot_functions.txt]

--sets is what host64 writes with FFXI_CODE_SETS (runtime/portable/
codesets.c): a line per 15 s window of the functions entered in it, as
offsets from codesets_frame in --host. That host64's translation must be
built with XI_GEN_CFLAGS=-finstrument-functions-after-inlining. Each
function's size is its PowerPC size, read from the objects of
`tools/build_wii.py codesize` (build/wii/obj/codesize-{all,ffxi}-Os).

It prints each window's working set (the PowerPC bytes of the functions that
ran in it), the union over the run, and the hot set: the functions that ran
in the most windows, the smallest first among equals, up to --budget-mb.
--out gets the hot set as "module name" lines, in the order the Wii's link
takes them: resident in MEM1, the rest paged from the code region.
"""
import argparse
import collections
import glob
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import wii_toolchain as tc  # pylint: disable=wrong-import-position


def host_names(host):
    """{address: [names]} from the host's symbol table, and codesets_frame."""
    out = subprocess.run(['nm', '--defined-only', host],
                         capture_output=True,
                         text=True,
                         check=True).stdout
    by_addr = collections.defaultdict(list)
    base = None
    for line in out.splitlines():
        parts = line.split()
        if len(parts) != 3 or parts[1] not in 'tTwW':
            continue
        addr, name = int(parts[0], 16), parts[2]
        # Mach-O names carry a leading underscore.
        if sys.platform == 'darwin' and name.startswith('_'):
            name = name[1:]
        by_addr[addr].append(name)
        if name == 'codesets_frame':
            base = addr
    if base is None:
        sys.exit(f'{host}: no codesets_frame (not a host64 with '
                 'runtime/portable/codesets.c)')
    return by_addr, base


def ppc_sizes(nm, opt):
    """{(module, name): PowerPC bytes}, from the codesize objects."""
    sizes = {}
    for module in ('all', 'ffxi'):
        folder = os.path.join(str(tc.OUT), 'obj', f'codesize-{module}-{opt}')
        objs = sorted(glob.glob(os.path.join(folder, '*.o')))
        if not objs:
            sys.exit(f'no {folder}: run tools/build_wii.py codesize --opt '
                     f'{opt} first')
        for chunk in range(0, len(objs), 32):
            out = subprocess.run([nm, '-S', '--defined-only'] +
                                 objs[chunk:chunk + 32],
                                 capture_output=True,
                                 text=True,
                                 check=True,
                                 env=tc.env()).stdout
            for line in out.splitlines():
                parts = line.split()
                if len(parts) == 4 and parts[2] in 'tT':
                    sizes[(module, parts[3])] = int(parts[1], 16)
    return sizes


def read_windows(path, by_addr, base, sizes):
    """[(seconds, {(module, name)})] and the entries not in the translation."""

    def key_of(addr):
        names = by_addr.get(addr, [])
        for n in names:
            if n.startswith('ffxi_'):
                return ('ffxi', n)
        for n in names:
            if ('all', n) in sizes:
                return ('all', n)
        return None

    windows, unknown = [], 0
    with open(path, encoding='utf-8') as f:
        for line in f:
            parts = line.split()
            if not parts or parts[0] != 'W':
                continue
            fns = set()
            for off in parts[3:]:
                o = int(off, 16)
                if o >= 1 << 63:  # below codesets_frame: two's complement
                    o -= 1 << 64
                k = key_of(base + o)
                if k:
                    fns.add(k)
                else:
                    unknown += 1
            windows.append((float(parts[1]), fns))
    return windows, unknown


def mb(n):
    return n / 1048576.0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n', 1)[0])
    ap.add_argument('--sets', required=True)
    ap.add_argument('--host', required=True)
    ap.add_argument('--opt', default='Os')
    ap.add_argument('--budget-mb', type=float, default=10.0)
    ap.add_argument('--skip',
                    type=int,
                    default=1,
                    help='windows at the start not counted (start-up, '
                    'sign-in)')
    ap.add_argument('--out',
                    default=os.path.join(str(tc.OUT), 'hot_functions.txt'))
    a = ap.parse_args()
    tc.require()

    by_addr, base = host_names(a.host)
    sizes = ppc_sizes(tc.tool('nm'), a.opt)
    total = sum(sizes.values())
    windows, unknown = read_windows(a.sets, by_addr, base, sizes)
    if not windows:
        sys.exit(f'{a.sets}: no windows')
    counted = windows[a.skip:] or windows
    freq = collections.Counter(k for _, fns in counted for k in fns)
    union = set(k for _, fns in windows for k in fns)

    print(f'the translation for the Broadway (-{a.opt}): {len(sizes)} '
          f'functions, {mb(total):.2f} MB')
    print(f'{len(windows)} windows of 15 s ({a.skip} skipped at the start); '
          f'{unknown} entries not in the translation')
    print('per window (seconds from the first, functions, PowerPC MB):')
    for t, fns in windows:
        print(f'  {t:7.1f} s  {len(fns):6d}  '
              f'{mb(sum(sizes[k] for k in fns)):6.2f} MB')
    print(f'union over the run: {len(union)} functions, '
          f'{mb(sum(sizes[k] for k in union)):.2f} MB')

    # The most windows first, then the smallest: more functions fit.
    order = sorted(freq, key=lambda k: (-freq[k], sizes[k], k))
    budget, hot, used = a.budget_mb * 1048576, [], 0
    for k in order:
        if used + sizes[k] > budget:
            continue
        hot.append(k)
        used += sizes[k]
    hot_set = set(hot)
    print(f'hot set within {a.budget_mb:g} MB: {len(hot)} functions, '
          f'{mb(used):.2f} MB')
    print('what each counted window needs beyond it (the paged code it runs):')
    beyond = []
    for t, fns in counted:
        extra = sum(sizes[k] for k in fns if k not in hot_set)
        beyond.append(extra)
        n = sum(1 for k in fns if k not in hot_set)
        print(f'  {t:7.1f} s  {mb(extra):6.2f} MB in {n} functions')
    beyond.sort()
    print(f'beyond the hot set: median {mb(beyond[len(beyond) // 2]):.2f} MB, '
          f'max {mb(beyond[-1]):.2f} MB a window')
    os.makedirs(os.path.dirname(a.out), exist_ok=True)
    with open(a.out, 'w', encoding='utf-8') as f:
        for module, name in hot:
            f.write(f'{module} {name}\n')
    print(f'wrote {a.out}')


if __name__ == '__main__':
    main()
