#!/usr/bin/env python3
"""Checks that the cut translation fuses no float operation the base does not.

  python3 tools/build_wii.py rcut-check BASE_TRANSLATION [--jobs N]
  python3 tools/wii_rcut_check.py BASE_TRANSLATION [--cut DIR] [--jobs N]

XI_RECOMP_FRCW drops each x87 result's precision-control test (fr_cw) for
the value itself (fr_keep), and XI_RECOMP_FTOL changes the moves at _ftol's
calls. Neither changes a float operation the C asks for. But GNU C contracts
a product into the next sum by default (one fmadd, rounded once), and the
DOL's translation is built that way, so a line the cut fuses and the base
does not would give a different result. fr_keep's empty asm is there to stop
that.

The cut changes text within a line, so both translations have the same
lines. Both are compiled as the DOL compiles generated/wii-all and compared
line by line: every fused operation on a line of the cut must be fused on
that line of the base too. Lines the base fused and the cut does not are
counted apart: there GCC fused a product across fr_cw's branch, and the cut
rounds each operation as the x87 does.

BASE_TRANSLATION is a translation made without the switches. It prints each
file's code size both ways, the totals and the counts, and exits 1 if the
cut fuses a line the base does not.
"""
import argparse
import collections
import concurrent.futures
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'tools'))

FUSED = re.compile(r'^(fn?m(add|sub)s?|ps_n?m(add|sub)|ps_madds[01])$')
FP = re.compile(r'^(f(add|sub|mul|div|madd|msub|nmadd|nmsub|res|rsqrte|sqrt|'
                r'sel|rsp|cti\w*|cfid\w*|abs|nabs|neg)s?\.?|'
                r'ps_(add|sub|mul|div|madd|msub|nmadd|nmsub|muls[01]|madds[01]|'
                r'sum[01]|res|rsqrte|sel|abs|nabs|neg))$')
LINE = re.compile(r'^(\S+\.(?:c|h|inc)):(\d+)')
INSN = re.compile(r'^\s*[0-9a-f]+:\s+(\S+)')
# The DOL's translation of FFXiMain has RD as the constant 0.
DOL_EXTRA = ['-w', '-DXI_RD_ZERO']


def text_size(size_tool, obj):
    out = subprocess.run([size_tool, '-A', str(obj)],
                         capture_output=True,
                         text=True,
                         check=True).stdout
    n = 0
    for ln in out.splitlines():
        f = ln.split()
        if len(f) >= 2 and f[0].startswith('.text') and f[1].isdigit():
            n += int(f[1])
    return n


def lines(objdump, obj):
    """The float operations of each source line, and counts.

    Returns:
        ({'file:line': set of operations}, Counter of insns, fused, frsp).
    """
    out = subprocess.run([objdump, '-dl', '--no-show-raw-insn',
                          str(obj)],
                         capture_output=True,
                         text=True,
                         check=True).stdout
    by, cur, n = collections.defaultdict(set), '?', collections.Counter()
    for ln in out.splitlines():
        m = LINE.match(ln)
        if m:
            cur = Path(m.group(1)).name + ':' + m.group(2)
            continue
        m = INSN.match(ln)
        if not m:
            continue
        op = m.group(1).rstrip('.')
        n['insns'] += 1
        if FP.match(op):
            by[cur].add(op)
            n['fused'] += bool(FUSED.match(op))
            n['frsp'] += op == 'frsp'
    return by, n


def compare(tools, a, b):
    objdump, size_tool = tools
    la, na = lines(objdump, a)
    lb, nb = lines(objdump, b)
    bad, unfused = [], 0
    for k in sorted(set(la) | set(lb)):
        sa, sb = la.get(k, set()), lb.get(k, set())
        fa = {o for o in sa if FUSED.match(o)}
        fb = {o for o in sb if FUSED.match(o)}
        if fb and not fb <= fa:
            ops_a = ' '.join(sorted(sa)) or '-'
            ops_b = ' '.join(sorted(sb)) or '-'
            bad.append(f'{k}: {ops_a} / {ops_b}')
        elif fa and fa != fb:
            unfused += 1
    return (a.name, text_size(size_tool, a), text_size(size_tool,
                                                       b), na, nb, bad, unfused)


def _sources(base, cut):
    srcs_b = sorted(str(p) for p in base.glob('funcs_*.c'))
    srcs_c = sorted(str(p) for p in cut.glob('funcs_*.c'))
    if [Path(s).name for s in srcs_b] != [Path(s).name for s in srcs_c
                                         ] or not srcs_c:
        raise SystemExit(f'rcut-check: {base} and {cut} do not have the same '
                         'funcs_*.c files')
    for sb, sc in zip(srcs_b, srcs_c):
        if (Path(sb).read_text(encoding='utf-8').count('\n')
                != Path(sc).read_text(encoding='utf-8').count('\n')):
            raise SystemExit(f'rcut-check: {Path(sc).name} has another number '
                             'of lines in the two translations')
    return srcs_b, srcs_c


def check(base, cut, jobs):
    """Compiles and compares; returns the exit status."""
    # pylint: disable=import-outside-toplevel
    import build_wii
    import wii_toolchain as tc
    srcs_b, srcs_c = _sources(base, cut)
    ob = build_wii.compile_many(srcs_b,
                                'rcut-check-base',
                                ['-I' + str(base)] + DOL_EXTRA,
                                jobs=jobs,
                                opt='-Os')
    oc = build_wii.compile_many(srcs_c,
                                'rcut-check-cut', ['-I' + str(cut)] + DOL_EXTRA,
                                jobs=jobs,
                                opt='-Os')
    tools = (tc.tool('objdump'), tc.tool('size'))
    tot = collections.Counter()
    n_bad = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as ex:
        for name, sa, sb, na, nb, bad, unfused in ex.map(
                lambda p: compare(tools, *p), zip(ob, oc)):
            tot['text_base'] += sa
            tot['text_cut'] += sb
            tot['unfused'] += unfused
            for k in ('fused', 'frsp', 'insns'):
                tot[k + '_base'] += na[k]
                tot[k + '_cut'] += nb[k]
            alone = (f'; FUSED IN THE CUT ALONE {len(bad)}: ' +
                     '; '.join(bad[:4]) if bad else '')
            fused = (na['fused'], nb['fused'], na['frsp'], nb['frsp'])
            print(f'{name}: {sa} -> {sb} bytes ({sb - sa:+d}), fused '
                  f'{fused[0]} -> {fused[1]}, frsp {fused[2]} -> '
                  f'{fused[3]}{alone}')
            n_bad += bool(bad)
    d = tot['text_cut'] - tot['text_base']
    pct = 100.0 * d / max(tot['text_base'], 1)
    print(f'rcut check: {len(oc)} files, the translation\'s code ' +
          ('{text_base:,} -> {text_cut:,} bytes ').format_map(tot) +
          f'({d:+,}, {pct:+.2f}%); ' +
          ('fused operations {fused_base} -> {fused_cut} ({unfused} lines '
           'the base fused across fr_cw, as the x87 in the cut); frsp '
           '{frsp_base} -> {frsp_cut}; ').format_map(tot) +
          f'files with a line fused in the cut alone: {n_bad}')
    return 1 if n_bad else 0


def main():
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('base', help='a translation made without the switches')
    ap.add_argument('--cut',
                    default=str(ROOT / 'generated' / 'wii-all'),
                    help='the cut translation (default generated/wii-all)')
    ap.add_argument('--jobs', type=int, default=8)
    a = ap.parse_args()
    return check(Path(a.base).resolve(), Path(a.cut).resolve(), a.jobs)


if __name__ == '__main__':
    sys.exit(main())
