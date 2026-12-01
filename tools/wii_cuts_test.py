"""Runs the Wii translation cuts' tests on this computer.

  python3 tools/wii_cuts_test.py [x87cmp] [rcut] [--quick]

x87cmp: the x87 compare fusion against the unfused translation
(tests/x87cmp_test.py, .c). rcut: XI_RECOMP_FRCW, XI_RECOMP_RDATA and
XI_RECOMP_FTOL against the translation without them (tests/rcut_test.py,
.c). Both translate small functions with recomp/'s FunctionTranslator and
compare the two C versions run on the same state.

Each test runs four times: with XI_TRANSLATE_WII=1's set (upstream's
XI_TRANSLATE_FAST passes too), the same with x87_slots.py on, with the Wii
cuts alone, and the whole set against the translation without any Wii cut
("upstream"). The rcut test
keeps _ftol's calls (XI_FTOL_INLINE=0) so its FTOL cases test the cut. The
Python needs capstone and pefile; the C needs a host cc.
"""
import argparse
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, 'build', 'wii', 'cuts-test')
# The Wii cuts alone: upstream's passes off.
ALONE = {'XI_TRANSLATE_FAST': '0'}
UPSTREAM = {'XI_CUTS_PLAIN': 'upstream'}
CONFIGS = {
    'x87cmp': [('wii', {}), ('slots', {'XI_X87_SLOTS': '1'}),
               ('alone', ALONE), ('upstream', UPSTREAM)],
    'rcut': [('wii', {'XI_FTOL_INLINE': '0'}),
             ('slots', {'XI_FTOL_INLINE': '0', 'XI_X87_SLOTS': '1'}),
             ('alone', ALONE), ('upstream', UPSTREAM)],
}


def run_one(test, name, env, quick):
    out = os.path.join(OUT, f'{test}-{name}')
    shutil.rmtree(out, ignore_errors=True)
    gen = os.path.join(out, 'cases')
    e = dict(os.environ, XI_TRANSLATE_WII='1', **env)
    print(f'{test} ({name}): translating', flush=True)
    subprocess.run([sys.executable, os.path.join(ROOT, 'tests',
                                                 test + '_test.py'), gen],
                   env=e, check=True)
    cc = os.environ.get('CC') or shutil.which('cc') or 'gcc'
    flags = ['-O2', '-std=gnu11', '-fno-strict-aliasing', '-DRT_GUEST_WINDOW',
             '-DXI_WII_TRANSLATION', '-I' + os.path.join(ROOT, 'runtime'),
             '-I' + os.path.join(ROOT, 'runtime', 'portable'), '-I' + gen]
    objs = []
    srcs = [(os.path.join(ROOT, 'tests', test + '_test.c'),
             ['-Wall', '-Wextra', '-Werror'])]
    srcs += [(os.path.join(gen, f), ['-w']) for f in sorted(os.listdir(gen))
             if f.endswith('.c')]
    procs = []
    for src, extra in srcs:
        obj = os.path.join(out, os.path.basename(src) + '.o')
        objs.append(obj)
        procs.append(subprocess.Popen([cc] + flags + extra +
                                      ['-c', src, '-o', obj]))
    if any(p.wait() for p in procs):
        raise SystemExit(f'{test} ({name}): did not compile')
    exe = os.path.join(out, test + '_test')
    subprocess.run([cc, '-o', exe] + objs + ['-lm'], check=True)
    r = subprocess.run([exe] + (['quick'] if quick else []), check=False)
    return r.returncode == 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n', 1)[0])
    ap.add_argument('tests', nargs='*', default=list(CONFIGS),
                    choices=list(CONFIGS))
    ap.add_argument('--quick', action='store_true',
                    help='fewer random operands per case')
    a = ap.parse_args()
    failed = [(t, n) for t in a.tests for n, env in CONFIGS[t]
              if not run_one(t, n, env, a.quick)]
    for t, n in failed:
        print(f'FAILED: {t} ({n})')
    if failed:
        raise SystemExit(1)
    print('all passed')


if __name__ == '__main__':
    main()
