#!/usr/bin/env python3
"""Build XI on Anything's Nintendo Wii port (homebrew, devkitPPC + libogc).

  python3 tools/build_wii.py plat-test
        the platform layer's self-test as build/wii/plat_test.dol. It checks
        the guest window on the MMU, paging to the SD card, files, threads
        and time, one PASS or FAIL line each. Run it in Dolphin or from the
        Homebrew Channel.

Only this build defines FFXI_WII. Every Wii change in shared code sits behind
it, so the other ports compile exactly as before.

Without devkitPro installed, this runs itself in devkitPro's Docker image
(wii_toolchain.py).
"""
import argparse
import concurrent.futures
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import wii_toolchain as tc  # pylint: disable=wrong-import-position

ROOT, OUT = tc.ROOT, tc.OUT
APP_DIR = 'apps/xi-on-anything'  # on the SD card
MACHDEP = ['-DGEKKO', '-mrvl', '-mcpu=750', '-meabi', '-mhard-float']
PLAT = 'platforms/wii'


def flags():
    inc = ['runtime', 'runtime/portable', PLAT, 'generated', 'third_party/stb']
    return MACHDEP + [
        '-O2', '-g', '-ffunction-sections', '-fdata-sections',
        '-fno-strict-aliasing', '-DFFXI_WII', '-DWL_HITCLOCK_NONE'
    ] + ['-I' + str(ROOT / i) for i in inc] + [
        '-I' + str(tc.LIBOGC / 'include'),
        '-I' + str(tc.PORTLIBS / 'include'),
    ]


def run(args, **kw):
    args = [str(a) for a in args]
    line = ' '.join(args)
    print('> ' + (line if len(line) < 200 else line[:200] + ' ...'),
          flush=True)
    kw.setdefault('cwd', ROOT)
    subprocess.run(args, check=True, env=tc.env(), **kw)


def stale(obj, key, deps):
    """Whether obj needs building: a new key, or a header it read changed."""
    stamp = obj.with_suffix('.stamp')
    if not obj.exists() or not stamp.exists() or not deps.exists():
        return True
    if stamp.read_text() != key:
        return True
    text = deps.read_text().replace('\\\n', ' ').split(':', 1)[-1]
    built = obj.stat().st_mtime_ns
    for dep in text.split():
        p = Path(dep) if Path(dep).is_absolute() else ROOT / dep
        if not p.exists() or p.stat().st_mtime_ns > built:
            return True
    return False


def compile_one(job):
    src, obj, extra = job
    s = ROOT / src
    obj.parent.mkdir(parents=True, exist_ok=True)
    compiler = tc.tool('gcc')
    f = flags() + list(extra) + ([] if s.suffix == '.S' else ['-std=gnu11'])
    key = hashlib.sha256(s.read_bytes() +
                         json.dumps([compiler, f]).encode()).hexdigest()
    deps = obj.with_suffix('.d')
    if stale(obj, key, deps):
        cmd = [compiler] + f + ['-MMD', '-MF', str(deps), '-c', str(s), '-o',
                                str(obj)]
        r = subprocess.run(cmd, cwd=ROOT, text=True, capture_output=True,
                           env=tc.env(), check=False)
        if r.returncode:
            return src, r.stdout + r.stderr
        obj.with_suffix('.stamp').write_text(key)
    return str(obj), None


def compile_many(srcs, group, extra=()):
    jobs = [(s, OUT / 'obj' / group / (s.replace('/', '_') + '.o'), extra)
            for s in srcs]
    print(f'{group}: {len(jobs)} files', flush=True)
    errors = []
    with concurrent.futures.ThreadPoolExecutor() as ex:
        for name, err in ex.map(compile_one, jobs):
            if err:
                errors.append((name, err))
    for name, err in errors:
        print(name + '\n' + err[-6000:], file=sys.stderr)
    if errors:
        raise SystemExit(1)
    return [j[1] for j in jobs]


def tls_scripts():
    """libogc's linker scripts with thread-local storage added.

    libogc's have no .tdata/.tbss rules and no TLS segment, so every
    _Thread_local would land at offset 0 of nothing. Here they form one TLS
    block, which tls_wii.c copies for each thread. .sdata2's end is marked
    too: libogc reads its constants through r2, the thread pointer, so each
    block starts with a copy of .sdata2. Unwind tables are dropped: nothing
    reads them, and they cost over 1 MB of MEM1 in the game.
    """
    src = tc.DKP / 'devkitPPC/powerpc-eabi/lib'
    out = OUT / 'ld'
    out.mkdir(parents=True, exist_ok=True)
    common_tls = (out / 'libogc_common_tls.ld').as_posix()
    rvl = (src / 'rvl.ld').read_text().replace(
        'INCLUDE libogc_common.ld', f'INCLUDE "{common_tls}"')
    common = (src / 'libogc_common.ld').read_text()
    phdrs = 'bss  PT_LOAD;\n'
    sbss = '\t.sbss . (NOLOAD) : {'
    sd2 = '\t\t*(.sbss2 .sbss2.* .gnu.linkonce.sb2.*)\n'
    top = 'SECTIONS {\n'
    if (phdrs not in common or sbss not in common or sd2 not in common
            or common.count(top) != 1 or common_tls not in rvl):
        raise SystemExit(f'{src}: libogc\'s linker scripts changed')
    common = common.replace(phdrs, phdrs + '\ttls  PT_TLS;\n', 1)
    common = common.replace(
        sbss, '\t.tdata : ALIGN_WITH_INPUT {\n'
        '\t\t__xi_tdata_start = .;\n'
        '\t\t*(.tdata .tdata.* .gnu.linkonce.td.*)\n'
        '\t\t__xi_tdata_end = .;\n'
        '\t} :data :tls = 0\n\n'
        '\t.tbss : {\n'
        '\t\t__xi_tbss_start = .;\n'
        '\t\t*(.tbss .tbss.* .gnu.linkonce.tb.*)\n'
        '\t\t*(.tcommon)\n'
        '\t\t__xi_tbss_end = .;\n'
        '\t} :data :tls\n\n' + sbss, 1)
    common = common.replace(sd2, sd2 + '\t\t__xi_sdata2_end = .;\n', 1)
    common = common.replace(
        top, top + '\t/DISCARD/ : { EXCLUDE_FILE(*crtbegin.o *crtend.o) '
        '*(.eh_frame .eh_frame.* .eh_frame_hdr .eh_frame_entry '
        '.eh_frame_entry.*) }\n', 1)
    common += ('\nASSERT(__xi_sdata2_end - __SDATA2_START__ <= 0x1000, '
               '".sdata2 is over the 4 KB a thread block keeps for it")\n')
    (out / 'rvl.ld').write_text(rvl)
    (out / 'libogc_common_tls.ld').write_text(common)
    return out


def elf_to_dol(elf, dol, skip=('xicode',)):
    """A DOL from an ELF's sections, leaving out those in skip.

    elf2dol works from segments, and the linker puts the paged code region
    (xicode, at 0x20000000) in one segment with the program's own sections.
    """
    b = Path(elf).read_bytes()
    if b[:4] != b'\x7fELF' or b[4] != 1 or b[5] != 2:
        raise SystemExit(f'{elf}: not a 32-bit big-endian ELF')
    entry, shoff = (struct.unpack_from('>I', b, 24)[0],
                    struct.unpack_from('>I', b, 32)[0])
    shentsize, shnum, shstrndx = struct.unpack_from('>HHH', b, 46)
    secs = [
        struct.unpack_from('>IIIIIIIIII', b, shoff + i * shentsize)
        for i in range(shnum)
    ]
    strtab = secs[shstrndx][4]

    def name_of(s):
        return b[strtab + s[0]:b.index(b'\0', strtab + s[0])].decode()

    shf_alloc, shf_exec, sht_nobits = 0x2, 0x4, 8
    text, data, bss = [], [], []
    for s in secs:
        typ, fl, addr, off, size = s[1], s[2], s[3], s[4], s[5]
        if not fl & shf_alloc or not size or name_of(s) in skip:
            continue
        if typ == sht_nobits:
            bss.append((addr, size))
        else:
            (text if fl & shf_exec else data).append(
                (addr, b[off:off + size]))

    def runs(parts, most, what):
        out = []
        for addr, chunk in sorted(parts):
            if out and 0 <= addr - (out[-1][0] + len(out[-1][1])) <= 0x1000:
                prev_addr, prev = out[-1]
                gap = bytes(addr - (prev_addr + len(prev)))
                out[-1] = (prev_addr, prev + gap + chunk)
            else:
                out.append((addr, chunk))
        if len(out) > most:
            raise SystemExit(f'{elf}: {len(out)} {what} ranges; a DOL has '
                             f'room for {most}')
        return out

    text, data = runs(text, 7, 'code'), runs(data, 11, 'data')
    offs, addrs, sizes, body, at = [0] * 18, [0] * 18, [0] * 18, b'', 0x100
    slots = text + [None] * (7 - len(text)) + data + [None] * (11 - len(data))
    for i, item in enumerate(slots):
        if item is None:
            continue
        addr, chunk = item
        chunk += bytes(-len(chunk) % 32)
        offs[i], addrs[i], sizes[i] = at, addr, len(chunk)
        body += chunk
        at += len(chunk)
    lo = min(a for a, _ in bss) if bss else 0
    hi = max(a + n for a, n in bss) if bss else 0
    head = struct.pack('>18I18I18IIII', *offs, *addrs, *sizes, lo, hi - lo,
                       entry)
    Path(dol).write_bytes(head + bytes(0x100 - len(head)) + body)


# libogc's IOS calls and the heap go through ios_trace.c and heap_watch.c,
# which keep what is in flight for the watchdog and count failed allocations.
WRAPS = ('IOS_Open', 'IOS_Close', 'IOS_Seek', 'IOS_Read', 'IOS_Write',
         'IOS_Ioctl', 'IOS_Ioctlv', 'malloc', 'calloc', 'realloc', 'memalign',
         'aligned_alloc', 'free')


def link_dol(objs, name, libs, code_region=False):
    """objs into build/wii/<name>.elf and .dol.

    code_region: the program has a paged code region (section xicode, at
    0x20000000). It goes to <name>_code.bin, which the MMU pages in from the
    card, and the DOL is made without it.
    """
    elf, dol = OUT / (name + '.elf'), OUT / (name + '.dol')
    full = OUT / (name + '.full.elf') if code_region else elf
    rsp = OUT / (name + '.rsp')
    rsp.write_text(''.join(f'"{o}"\n' for o in objs))
    link = ['-Wl,--wrap=' + f for f in WRAPS]
    if code_region:
        link.append('-Wl,--section-start=xicode=0x20000000')
    run([tc.tool('gcc'), '-g'] + MACHDEP + link + [
        '-Wl,-Map,' + str(OUT / (name + '.map')), '-Wl,--gc-sections',
        '@' + str(rsp), '-L' + str(tc.PORTLIBS / 'lib'),
        '-L' + str(tc.LIBOGC / 'lib/wii'), '-B' + str(tls_scripts())
    ] + libs + ['-o', full])
    if code_region:
        code = OUT / (name + '_code.bin')
        run([tc.tool('objcopy'), '-O', 'binary', '-j', 'xicode', full, code])
        elf_to_dol(full, dol)
        shutil.copyfile(full, elf)
    else:
        run([tc.dkp_tool('elf2dol'), elf, dol])
    print('built', dol, f'({dol.stat().st_size / 1e6:.2f} MB)')
    return dol


def sd_stage():
    """build/wii/sd: the SD card for Dolphin runs."""
    app = OUT / 'sd' / APP_DIR
    app.mkdir(parents=True, exist_ok=True)
    return app


# --- targets --------------------------------------------------------------
WII = [
    f'{PLAT}/{f}' for f in ('app_wii.c', 'net_stream.c', 'mmu_wii.c',
                            'tls_wii.c', 'ios_trace.c', 'heap_watch.c',
                            'exit_wii.c', 'dvm_cache_fix.c')
]
LIBS = ['-lfat', '-lwiiuse', '-lbte', '-logc', '-lm']
PLAT_TEST = [
    'runtime/portable/plat_posix.c', 'runtime/portable/gwin.c',
    f'{PLAT}/tests/wii_plat_test.c', f'{PLAT}/tests/wii_pager_test.c'
] + WII


def plat_test(args):
    del args
    tc.require()
    OUT.mkdir(parents=True, exist_ok=True)
    objs = compile_many(PLAT_TEST, 'plat-test')
    # The paged code region's test code is far from the rest of the
    # program both ways, so every call into or out of it is a long one.
    objs += compile_many([f'{PLAT}/tests/wii_code_test.c'], 'plat-test-code',
                         ['-mlongcall'])
    dol = link_dol(objs, 'plat_test', LIBS, code_region=True)
    shutil.copyfile(OUT / 'plat_test_code.bin',
                    sd_stage() / 'plat_test_code.bin')
    return dol


def in_docker(argv):
    """Runs this script in devkitPro's image, with the tree mounted."""
    print('devkitPro not found here: building in ' + tc.IMAGE, flush=True)
    uid = [] if sys.platform == 'win32' else [
        '-u', f'{os.getuid()}:{os.getgid()}'
    ]
    cmd = [tc.docker(), 'run', '--rm'] + uid + [
        '-v', f'{ROOT}:/src', '-w', '/src', '-e', 'XI_WII_BUILD_DIR',
        tc.IMAGE, 'python3', 'tools/build_wii.py'
    ] + argv
    env = dict(os.environ)
    out = Path(env.get('XI_WII_BUILD_DIR', OUT))
    if not out.resolve().is_relative_to(ROOT):
        raise SystemExit('XI_WII_BUILD_DIR must be inside the tree for '
                         'a Docker build')
    env['XI_WII_BUILD_DIR'] = '/src/' + out.resolve().relative_to(
        ROOT).as_posix()
    return subprocess.run(cmd, env=env, check=False).returncode


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n', 1)[0])
    sub = ap.add_subparsers(dest='target', required=True)
    sub.add_parser('plat-test')
    a = ap.parse_args()
    if not tc.DKP and tc.docker():
        sys.exit(in_docker(sys.argv[1:]))
    {'plat-test': plat_test}[a.target](a)


if __name__ == '__main__':
    main()
