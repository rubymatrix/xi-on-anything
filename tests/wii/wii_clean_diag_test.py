#!/usr/bin/env python3
"""The pager's cleaner diagnostics on the host, with a fake clock and locks.

The cleaner's scan, snapshot and pass are cut out of platforms/wii/mmu_wii.c,
and the beat's text out of main_wii.c, so the test runs the real counters and
early returns. wii_clean_diag_test.c supplies the platform calls. Only the
snapshot's sync instructions are left out; writes and commits are stubs
(wii_clean_test.c models their protocol).

Usage: python3 tests/wii/wii_clean_diag_test.py [--mutations] [--be]
--mutations also checks that four broken copies of the code fail.
XI_WII_BUILD_DIR sets the build folder (default build/wii).
"""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[2]
WII = ROOT / 'platforms/wii'
UNDER_TEST = 'clean_diag_under_test.h'

MUTANTS = [
    ('empty passes lost', '(*diag_checked()).no_batch += n == 0;',
     '(void)0;'),
    ('wait counted as held', 'g_clean_diag_on ? gettime() : 0',
     'g_clean_diag_on ? t0 : 0'),
    ('partial shortage lost', 'g_clean_diag_on && got < take / SWAP_GROUP',
     'g_clean_diag_on && !got'),
    ('IRQ guard lost',
     'uint32_t level = IRQ_Disable();\n\t++(*diag_checked()).locks;',
     'uint32_t level = 0;\n\t++(*diag_checked()).locks;'),
]


def cut(text, start, end):
    """text from the first start up to the first end after it."""
    a = text.index(start)
    return text[a:text.index(end, a)]


def source():
    """The code under test, as one header."""
    mmu = (WII / 'mmu_wii.c').read_text()
    beat = (WII / 'main_wii.c').read_text()
    scan = cut(mmu, 'struct CleanBatch {',
               '/*\n * Writes the batch, no lock held')
    timing = cut(mmu, 'static void clean_diag_lock(',
                 'static void *clean_main(')
    getter = cut(mmu, 'int xi_mmu_clean_diag(', 'int xi_mmu_pressure(')
    text = cut(beat, 'static int clean_diag_text(', 'static void stack_lines(')
    scan = scan.replace('__asm__ volatile("sync" ::: "memory");', '(void)0;')
    # Every read and write of the diagnostics must have interrupts off.
    code = re.sub(r'\bg_clean_diag\b', '(*diag_checked())',
                  scan + timing + getter)
    defines = '\n'.join(
        re.findall(r'^#define (?:F_\w+|PTE_[RC]|CLEAN_STAGE_PAGES)\s+[^\n]+',
                   mmu, re.M))
    return defines + '\n' + code + text


def main():
    """Builds and runs the test, then each mutant when asked."""
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--be', action='store_true',
                   help='32-bit big-endian PowerPC Linux, under qemu-ppc')
    p.add_argument('--mutations', action='store_true')
    a = p.parse_args()
    build = Path(os.environ.get('XI_WII_BUILD_DIR', ROOT / 'build/wii'))
    out = build / 'clean-test' / ('diag-be' if a.be else 'diag')
    out.mkdir(parents=True, exist_ok=True)
    cc = ('powerpc-linux-gnu-gcc' if a.be else
          os.environ.get('CC', shutil.which('cc') or 'clang'))
    cmd = [
        cc, '-O2', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-I',
        str(WII), '-I',
        str(out),
        str(ROOT / 'tests/wii/wii_clean_diag_test.c'), '-o',
        str(out / 'diag_test')
    ]
    if a.be:
        cmd.append('-static')
    runner = (['qemu-ppc'] if a.be else []) + [str(out / 'diag_test')]
    original = source()
    (out / UNDER_TEST).write_text(original)
    subprocess.run(cmd, check=True)
    subprocess.run(runner, check=True)
    if not a.mutations:
        return
    for name, old, new in MUTANTS:
        assert old in original, name
        (out / UNDER_TEST).write_text(original.replace(old, new, 1))
        subprocess.run(cmd, check=True)
        result = subprocess.run(runner, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, check=False)
        if result.returncode == 0:
            raise SystemExit('FAIL undetected mutation: ' + name)
        print('PASS detected mutation: ' + name, flush=True)
    (out / UNDER_TEST).write_text(original)
    subprocess.run(cmd, check=True)
    subprocess.run(runner, check=True)


if __name__ == '__main__':
    main()
