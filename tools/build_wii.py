#!/usr/bin/env python3
"""Builds XI on Anything's Nintendo Wii port and runs its tests.

  python3 tools/build_wii.py <target> [options]
  python3 tools/build_wii.py <target> --help

The console programs need devkitPPC and libogc (wii_toolchain.py says where
they are looked for). Without them, the script runs itself in devkitPro's
Docker image. The tests build with this computer's cc. Apple's linker has no
--wrap, so on macOS the tests that need it run in the same image.

With --be, a test is also built for 32-bit big-endian PowerPC Linux and run
under qemu-ppc. That needs a powerpc-linux-gnu GCC (XI_PPC_LINUX_CC) and
qemu-ppc (XI_QEMU_PPC).

The tests that check native code against the game's own read the Wii's
translation in generated/wii-all, which `host` makes. A DOL built from it is
built from your FFXiMain.dll and is never shared.

Only these builds define FFXI_WII. Every Wii change in shared code sits
behind it, so the other ports compile exactly as before.

Switches:
  XI_WII_BUILD_DIR     the output folder (default build/wii)
  XI_WII_JOBS          parallel compiles (default: one a CPU)
  XI_WII_LAYOUT        host's .text order file, or none (default: the
                       profile-ordered layout in platforms/wii/layout/)
  XI_WII_FP_EXACT=1    host as xi-on-anything-fpexact.dol: no fused
                       multiply-adds, so its floats are the x86's bit for bit
  XI_WII_HITCLOCK=1    the hit clock's probes built in
  XI_WII_KEEP_EH=1     keep the unwind tables
  XI_WII_BSS_OLD=1     some tables and queues at their desktop sizes
  XI_WII_MEMFASTOLD=1  newlib's memcpy and friends, not xiwl's
"""
import argparse
import collections
import concurrent.futures
import functools
import hashlib
import json
import os
import platform
import re
import shlex
import shutil
import struct
import subprocess
import sys
import threading
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import wii_toolchain as tc  # pylint: disable=wrong-import-position

ROOT, OUT = tc.ROOT, tc.OUT
APP_DIR = 'apps/xi-on-anything'  # on the SD card
MACHDEP = ['-DGEKKO', '-mrvl', '-mcpu=750', '-meabi', '-mhard-float']
PLAT = 'platforms/wii'
TESTS = 'tests/wii'
XIWL_DIR = ROOT / 'third_party/xiwl'
# The Wii's own translation, apart from the other ports': XI_TRANSLATE_WII
# makes it small enough for MEM1 (recomp/wii_cuts.py).
GEN_ALL, GEN_FFXI = 'generated/wii-all', 'generated/wii-ffxi'
# Where clang is stricter than GCC: it does not know GCC's optimize pragmas,
# and it warns of an unused static inline function and of a declaration
# right after a label.
WARN = ['-Wall', '-Wextra', '-Werror'] + ([
    '-Wno-unknown-pragmas', '-Wno-unused-function',
    '-Wno-unknown-warning-option', '-Wno-c23-extensions'
] if sys.platform == 'darwin' else [])
CAUGHT = {True: 'caught', False: 'NOT CAUGHT'}
APART = {True: 'apart', False: 'the same'}
PASSED = {True: 'pass', False: 'FAIL'}


def jobs_of(a=None):
    return (getattr(a, 'jobs', None) or int(os.environ.get('XI_WII_JOBS', 0)) or
            os.cpu_count() or 4)


def hitclock_flags():
    """XI_WII_HITCLOCK=1: the hit clock's probes built in. A timing DOL has
    none."""
    return ([] if os.environ.get('XI_WII_HITCLOCK') == '1' else
            ['-DWL_HITCLOCK_NONE'])


def flags(opt='-O2'):
    dirs = ['runtime', 'runtime/portable', PLAT, 'generated', 'third_party/stb']
    return MACHDEP + [
        opt, '-g', '-ffunction-sections', '-fdata-sections',
        '-fno-strict-aliasing', '-DFFXI_WII', '-DXI_WII_TRANSLATION'
    ] + hitclock_flags() + ['-I' + str(ROOT / i) for i in dirs] + [
        '-I' + str(tc.LIBOGC / 'include'),
        '-I' + str(tc.PORTLIBS / 'include'),
    ]


def run(args, **kw):
    args = [str(a) for a in args]
    line = ' '.join(args)
    print('> ' + (line if len(line) < 200 else line[:200] + ' ...'), flush=True)
    kw.setdefault('cwd', ROOT)
    kw.setdefault('env', tc.env())
    return subprocess.run(args, check=True, **kw)


_WARNED, _WARNED_LOCK = set(), threading.Lock()


@functools.lru_cache(maxsize=None)
def compiler_version(compiler):
    """The compiler's full version, part of each object's key.

    A devkitPPC replaced at the same path then rebuilds every object. One
    other than the lock's is named once: it builds, but not the measured
    sizes.
    """
    r = subprocess.run([compiler, '-dumpfullversion'],
                       capture_output=True,
                       text=True,
                       check=False)
    v = r.stdout.strip()
    if not Path(compiler).name.startswith('powerpc-eabi-'):
        return v
    try:
        import wii_lock  # pylint: disable=import-outside-toplevel
        locked = wii_lock.load()['devkitpro']['versions']['gcc']
    except (ImportError, OSError, ValueError, KeyError):
        locked = None
    with _WARNED_LOCK:
        first = compiler not in _WARNED
        _WARNED.add(compiler)
    if locked and v != locked and first:
        print(
            f'warning: {compiler} is GCC {v}, the lock pins '
            f'{locked}: python3 tools/build_wii.py toolchain-check',
            file=sys.stderr,
            flush=True)
    return v


def stale(obj, key, deps):
    """Whether obj needs building: a new key, or a header it read changed."""
    stamp = obj.with_suffix('.stamp')
    if not obj.exists() or not stamp.exists() or not deps.exists():
        return True
    if stamp.read_text() != key:
        return True
    text = deps.read_text().replace('\\\n', ' ').split(':', 1)[-1]
    built = obj.stat().st_mtime_ns
    for dep in shlex.split(text):
        p = Path(dep) if Path(dep).is_absolute() else ROOT / dep
        if not p.exists() or p.stat().st_mtime_ns > built:
            return True
    return False


# Sources whose code is mostly cold: -Os, their hot parts -O2 by attribute.
OS_SOURCES = ('runtime/portable/winapi/dsound.c', f'{PLAT}/sdl_wii.c')
# XI_WII_BSS_OLD=1: these tables and queues at their desktop sizes. Only
# these files take the switch, so flipping it does not rebuild the rest.
BSS_OLD_SOURCES = ('runtime/portable/gwin.c',
                   'runtime/portable/winapi/user32.c', 'host/modern.c')


def per_file(src):
    f = ['-Os'] if src in OS_SOURCES else []
    if os.environ.get('XI_WII_BSS_OLD') == '1' and src in BSS_OLD_SOURCES:
        f.append('-DFFXI_WII_BSS_OLD')
    return f


def memfast_old():
    """XI_WII_MEMFASTOLD=1: newlib's memcpy and friends, not xiwl's."""
    return os.environ.get('XI_WII_MEMFASTOLD') == '1'


def compile_one(job):
    src, obj, extra, opt, cc = job
    s = ROOT / src
    obj.parent.mkdir(parents=True, exist_ok=True)
    if cc:
        compiler, f = cc[0], list(cc[1]) + list(extra)
    else:
        compiler = tc.tool('gcc')
        f = flags(opt) + list(extra) + per_file(src) + ([] if s.suffix == '.S'
                                                        else ['-std=gnu11'])
    text = s.read_bytes()
    # __DATE__ and __TIME__ come from SOURCE_DATE_EPOCH. It is in the key
    # only for a source that uses them, so setting it does not rebuild the
    # translation.
    epoch = ([os.environ['SOURCE_DATE_EPOCH']]
             if os.environ.get('SOURCE_DATE_EPOCH') and
             (b'__DATE__' in text or b'__TIME__' in text) else [])
    # The machine too: one tree builds tests here and in Docker's x86-64.
    key = hashlib.sha256(text + json.dumps(
        [compiler, compiler_version(compiler),
         platform.machine(), f] + epoch).encode()).hexdigest()
    deps = obj.with_suffix('.d')
    if stale(obj, key, deps):
        cmd = [compiler
              ] + f + ['-MMD', '-MF',
                       str(deps), '-c',
                       str(s), '-o',
                       str(obj)]
        r = subprocess.run(cmd,
                           cwd=ROOT,
                           text=True,
                           capture_output=True,
                           env=tc.env(),
                           check=False)
        if r.returncode:
            return src, r.stdout + r.stderr
        obj.with_suffix('.stamp').write_text(key)
    return str(obj), None


def compile_many(srcs,
                 group,
                 extra=(),
                 jobs=None,
                 opt='-O2',
                 cc=None,
                 quiet=False):
    """srcs into objects under build/wii/obj/<group>.

    cc: (compiler, flags) in place of devkitPPC with flags(opt).
    """
    todo = [(s, OUT / 'obj' / group / (s.replace('/', '_') + '.o'), extra, opt,
             cc) for s in srcs]
    if not quiet:
        print(f'{group}: {len(todo)} files', flush=True)
    errors = []
    with concurrent.futures.ThreadPoolExecutor(jobs or jobs_of()) as ex:
        for name, err in ex.map(compile_one, todo):
            if err:
                errors.append((name, err))
    for name, err in errors:
        print(name + '\n' + err[-6000:], file=sys.stderr)
    if errors:
        raise SystemExit(1)
    return [j[1] for j in todo]


def tls_scripts():
    """libogc's linker scripts with thread-local storage added.

    libogc's have no .tdata/.tbss rules and no TLS segment, so every
    _Thread_local would land at offset 0 of nothing. Here they form one TLS
    block, which tls_wii.c copies for each thread. .sdata2's end is marked
    too: libogc reads its constants through r2, the thread pointer, so each
    block starts with a copy of .sdata2. Unwind tables are dropped unless
    XI_WII_KEEP_EH=1: nothing reads them, and they cost over 1 MB of MEM1 in
    the game.
    """
    src = tc.DKP / 'devkitPPC/powerpc-eabi/lib'
    out = OUT / 'ld'
    out.mkdir(parents=True, exist_ok=True)
    common_tls = (out / 'libogc_common_tls.ld').as_posix()
    rvl = (src / 'rvl.ld').read_text().replace('INCLUDE libogc_common.ld',
                                               f'INCLUDE "{common_tls}"')
    common = (src / 'libogc_common.ld').read_text()
    phdrs = 'bss  PT_LOAD;\n'
    sbss = '\t.sbss . (NOLOAD) : {'
    sd2 = '\t\t*(.sbss2 .sbss2.* .gnu.linkonce.sb2.*)\n'
    top = 'SECTIONS {\n'
    if (phdrs not in common or sbss not in common or sd2 not in common or
            common.count(top) != 1 or common_tls not in rvl):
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
    if os.environ.get('XI_WII_KEEP_EH') != '1':
        # crtbegin.o's frame is kept: its frame_dummy refers to it.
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
    Each section is padded to 32 bytes, which Dolphin needs to boot the game.
    """
    b = Path(elf).read_bytes()
    if b[:4] != b'\x7fELF' or b[4] != 1 or b[5] != 2:
        raise SystemExit(f'{elf}: not a 32-bit big-endian ELF')
    entry, shoff = (struct.unpack_from('>I', b,
                                       24)[0], struct.unpack_from('>I', b,
                                                                  32)[0])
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
            (text if fl & shf_exec else data).append((addr, b[off:off + size]))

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


def functions_in(obj):
    """{function: its disassembly} of an object, by devkitPPC's objdump."""
    # -M gekko: the default reads the paired-single words as another ISA.
    dis = subprocess.run([
        tc.tool('objdump'), '-d', '-M', 'gekko', '--no-show-raw-insn',
        str(obj)
    ],
                         capture_output=True,
                         text=True,
                         env=tc.env(),
                         check=False).stdout
    body, name = {}, None
    for line in dis.splitlines():
        m = re.match(r'^[0-9a-f]+ <(.+)>:$', line)
        if m:
            name = m.group(1)
            body.setdefault(name, '')
        elif name:
            body[name] += line + '\n'
    return body


def check_paired_singles(objs):
    """Refuses a game whose character skin lost its Broadway assembly.

    gxchars_core.c's paired-single skin and palette blend sit behind a guard
    on __PPC__. A guard devkitPPC does not meet builds the portable model
    instead, silently and much slower.
    """
    obj = [o for o in objs if Path(str(o)).name.endswith('gxchars_core.c.o')]
    if not obj:
        return
    body = functions_in(obj[0])

    def count(insn, names):
        text = ''.join(t for n, t in body.items() if names(n))
        return len(re.findall(r'\b' + insn + r'\b', text))

    skin = [n for n in body if re.match(r'skin_ps($|[._])', n)]
    skin_psq = count('psq_l', lambda n: n in skin)
    skin_dcbz = count('dcbz', lambda n: n in skin)
    blend_psq = count(
        'psq_l', lambda n: n == 'gxc_pal_blend' or n.startswith('pal_entry'))
    comp_dcbz = count('dcbz', lambda n: n.startswith('gxc_pal_compose'))
    print(f'paired singles: skin_ps {skin_psq} psq_l, {skin_dcbz} dcbz; '
          f'palette blend {blend_psq} psq_l, compose {comp_dcbz} dcbz')
    if not skin or skin_psq < 16 or not skin_dcbz:
        raise SystemExit(f'{obj[0]}: skin_ps has no Broadway assembly '
                         '(host/gxchars_core.c GXC_HAVE_PS)')
    if blend_psq < 24 or comp_dcbz < 3:
        raise SystemExit(f'{obj[0]}: the palette blend has no Broadway '
                         'assembly (host/gxchars_core.c GXC_HAVE_PS)')


# libogc's IOS calls and the heap go through ios_trace.c and heap_watch.c,
# which keep what is in flight for the watchdog and count failed allocations.
WRAPS = ('IOS_Open', 'IOS_Close', 'IOS_Seek', 'IOS_Read', 'IOS_Write',
         'IOS_Ioctl', 'IOS_Ioctlv', 'malloc', 'calloc', 'realloc', 'memalign',
         'aligned_alloc', 'free')


def link_dol(objs, name, libs, code_region=False, link=(), relocs=False):
    """objs into build/wii/<name>.elf and .dol.

    code_region: the program has a paged code region (section xicode, at
    0x20000000). It goes to <name>_code.bin, which the MMU pages in from the
    card, and the DOL is made without it. relocs: the ELF keeps its code's
    and data's relocations, for wii_layout.py's compare of two links. The DOL
    is the same bytes either way.
    """
    elf, dol = OUT / (name + '.elf'), OUT / (name + '.dol')
    if name.startswith('xi-on-anything'):
        check_paired_singles(objs)
    full = OUT / (name + '.full.elf') if code_region else elf
    rsp = OUT / (name + '.rsp')
    rsp.write_text(''.join(f'"{o}"\n' for o in objs))
    link = ['-Wl,--wrap=' + f for f in WRAPS] + list(link)
    if code_region:
        link.append('-Wl,--section-start=xicode=0x20000000')
    if relocs:
        link.append('-Wl,--emit-relocs')
    run([tc.tool('gcc'), '-g'] + MACHDEP + link + [
        '-Wl,-Map,' + str(OUT / (name + '.map')), '-Wl,--gc-sections', '@' +
        str(rsp), '-L' + str(tc.PORTLIBS / 'lib'), '-L' +
        str(tc.LIBOGC / 'lib/wii'), '-B' + str(tls_scripts())
    ] + libs + ['-o', full])
    if relocs:
        run([tc.tool('objcopy'), '--remove-section=.rela.debug*', full])
    if code_region:
        code = OUT / (name + '_code.bin')
        run([tc.tool('objcopy'), '-O', 'binary', '-j', 'xicode', full, code])
        print(f'code region: {code} ({code.stat().st_size / 1024:.0f} KB)')
        elf_to_dol(full, dol)
        shutil.copyfile(full, elf)
    else:
        elf_to_dol(elf, dol)
    print('built', dol, f'({dol.stat().st_size / 1e6:.2f} MB)')
    return dol


def sd_stage():
    """build/wii/sd: the SD card for Dolphin runs."""
    sd = OUT / 'sd'
    (sd / APP_DIR).mkdir(parents=True, exist_ok=True)
    return sd


# --- the platform layer's self-test ------------------------------------------
WII = [
    f'{PLAT}/{f}' for f in ('app_wii.c', 'net_stream.c', 'mmu_wii.c',
                            'tls_wii.c', 'ios_trace.c', 'heap_watch.c',
                            'exit_wii.c', 'dvm_cache_fix.c')
]
LIBS = ['-lfat', '-lwiiuse', '-lbte', '-logc', '-lm']
PLAT_TEST = [
    'runtime/portable/plat_posix.c', 'runtime/portable/gwin.c',
    'runtime/portable/memsites.c', f'{PLAT}/tests/wii_plat_test.c',
    f'{PLAT}/tests/wii_pager_test.c'
] + WII


def plat_test(a):
    del a
    tc.require()
    OUT.mkdir(parents=True, exist_ok=True)
    objs = compile_many(PLAT_TEST, 'plat-test')
    # The paged code region's test code is far from the rest of the
    # program both ways, so every call into or out of it is a long one.
    objs += compile_many([f'{PLAT}/tests/wii_code_test.c'], 'plat-test-code',
                         ['-mlongcall'])
    dol = link_dol(objs, 'plat_test', LIBS, code_region=True)
    shutil.copyfile(OUT / 'plat_test_code.bin',
                    sd_stage() / APP_DIR / 'plat_test_code.bin')
    return dol


# --- the resident loader -----------------------------------------------------
# Sent once through the Homebrew Channel, it takes later runs on the network
# and every exit returns to it. It writes programs to the card, so it links
# the libdvm cache fix.
LOADER = [
    f'{PLAT}/loader/loader.c', f'{PLAT}/loader/go.S',
    f'{PLAT}/loader/return_stub.S', f'{PLAT}/dvm_cache_fix.c'
]
LOADER_ROOM = 0x60000 - 0x2000  # its copy in MEM2 (loader/return_area.h)


def loader(a):
    """build/wii/xi-loader.dol, linked with libogc's own rvl.ld."""
    del a
    tc.require()
    OUT.mkdir(parents=True, exist_ok=True)
    objs = compile_many(LOADER, 'loader', ['-Wall', '-Wextra'], opt='-Os')
    elf, dol = OUT / 'xi-loader.elf', OUT / 'xi-loader.dol'
    run([tc.tool('gcc'), '-g'] + MACHDEP +
        ['-Wl,--gc-sections', '-Wl,-Map,' + str(OUT / 'xi-loader.map')] + objs +
        [
            '-L' + str(tc.PORTLIBS / 'lib'), '-L' +
            str(tc.LIBOGC / 'lib/wii'), '-lfat', '-logc', '-lm', '-o', elf
        ])
    elf_to_dol(elf, dol)
    n = dol.stat().st_size
    if n > LOADER_ROOM:
        raise SystemExit(f'{dol}: {n} bytes, over the {LOADER_ROOM} its '
                         'copy in MEM2 has')
    print('built', dol, f'({n / 1024:.0f} of {LOADER_ROOM // 1024} KB)')
    return dol


# --- xiwl: the platform library and the Direct3D 8 device on GX -------------
# The members the game links. --gc-sections drops what nothing calls.
XIWL = [
    ('xbox_d3d8', [
        'xbox/d3d8/device/' + f + '.c'
        for f in ('device memory raster vertex draw batch combine texture '
                  'target texture_cube stencil light vbcache fetchcache '
                  'dlist').split()
    ]),
    ('xbox', ['xbox/gpu/xbox_tex.c']),
    ('platform', [
        'wl/platform/' + f + '.c'
        for f in ('mem_heap mem mem_bats mem_census ring log_ring log_writer '
                  'io fs gx_common gx_fifo_decode gx_record gx_raw gx_pkt '
                  'gx_statefull gx_rules fault_note fpowner gx_shadow '
                  'tex_trace gx_target gx_reach gx_vertex stack tev backtrace '
                  'net net_stream gx_direct_list gx_direct_list_words fat_map '
                  'present video_mode xfb profile hwcount hwcount_app hitclock '
                  'input_shape input_reports shutdown gx_fifo audio_gain '
                  'sdk_ogc gx_ledger').split()
    ] + [
        'wl/platform/wii/' + f + '.c'
        for f in ('memfast_wii dabr_wii crash_wii fpowner_wii audio_wii '
                  'backtrace_wii exit_wii fs_wii gx_wii gx_direct_wii '
                  'gx_raw_wii gx_pkt_wii gx_record_wii gx_flush_wii '
                  'gx_hang_wii gx_target_wii input_wii log_wii hwcount_wii '
                  'mem_wii net_wii profile_wii tev_wii thread_wii video_wii '
                  'sdk_gx sdk_os sdk_vi dvm_cache_wii gx_ledger_wii').split()
    ]),
    ('codec', ['wl/codec/gx_tex.c']),
    ('base', ['wl/base/' + f + '.c' for f in ('base', 'log', 'arena', 'hash')]),
]
XIWL_WARNINGS = [
    '-Wall', '-Wextra', '-Wshadow', '-Wconversion', '-Wstrict-prototypes',
    '-Wmissing-prototypes', '-Wvla', '-Wundef', '-Werror'
]


def xiwl_inc():
    """What the port compiles against the library with.

    __FILE__ is the path inside the library, wherever the tree is.
    """
    return ['-I' + str(XIWL_DIR), '-ffile-prefix-map=' + str(XIWL_DIR) + '/='
           ] + hitclock_flags()


def xiwl_flags(lib, src):
    """xiwl's own options: a release build, -O3 but in wl_base."""
    f = ['-I' + str(XIWL_DIR), '-isystem', str(tc.LIBOGC / 'include')]
    f += MACHDEP[1:] + [
        '-ffunction-sections', '-fdata-sections', '-D__wii__', '-DGEKKO', '-g',
        '-O2', '-DNDEBUG', '-std=c11', '-ffp-contract=off',
        '-fno-asynchronous-unwind-tables', '-fno-unwind-tables'
    ] + XIWL_WARNINGS + hitclock_flags()
    f += [] if lib == 'base' else ['-O3']
    # The platform library's memcpy and friends replace newlib's everywhere,
    # through the link's wraps (XIWL_LINK). Without them memfast_wii.c must
    # not define its wraps, which call __real_*.
    if lib == 'platform' and not (src.endswith('memfast_wii.c') and
                                  memfast_old()):
        f.append('-DWL_MEMFAST_WRAP=1')
    if src.endswith('dvm_cache_wii.c'):
        f += ['-Wno-conversion', '-Wno-sign-conversion']
    if src.endswith('memfast_wii.c'):
        # Its loops must not turn back into calls of what it replaces.
        f += ['-fno-builtin', '-fno-tree-loop-distribute-patterns']
    return f + ['-ffile-prefix-map=' + str(XIWL_DIR) + '/=']


# sched_yield that yields (devkitPPC's does not), the paired-single
# quantisation registers set before main, libogc's GX calls through xiwl's
# state ledger, and libdvm's disc cache with its straddle bug fixed (taken
# from xiwl, ahead of libfat's).
XIWL_GX_WRAPPED = (
    'SetViewport LoadProjectionMtx LoadPosMtxImm LoadNrmMtxImm LoadTexMtxImm '
    'SetCurrentMtx SetNumTexGens SetTexCoordGen SetTexCoordGen2 ClearVtxDesc '
    'SetVtxDesc SetVtxAttrFmt SetArray Begin BeginDispList EndDispList '
    'CallDispList SetNumChans SetChanCtrl SetChanAmbColor SetChanMatColor '
    'LoadLightObj SetNumTevStages SetTevOrder SetTevSwapMode SetTevKColorSel '
    'SetTevKAlphaSel SetTevColorIn SetTevAlphaIn SetTevColorOp SetTevAlphaOp '
    'SetTevOp SetTevSwapModeTable SetTevKColor SetTevColor SetTevDirect '
    'SetNumIndStages LoadTexObj LoadTexObjPreloaded LoadTlut SetScissor '
    'SetBlendMode SetZMode SetZCompLoc SetAlphaCompare SetColorUpdate '
    'SetAlphaUpdate SetCullMode SetDither SetZTexture SetFog SetPixelFmt '
    'SetFieldMode SetCopyClear SetCopyFilter SetTexCopySrc '
    'SetDispCopySrc').split()
XIWL_LINK = [
    '-Wl,--wrap=sched_yield', '-Wl,-u,wl_platform_wii_gqr_init',
    '-Wl,-u,__wrap_GX_Begin'
] + ['-Wl,--wrap=GX_' + f for f in XIWL_GX_WRAPPED
    ] + ['-Wl,-u,dvmDiscCacheCreate'] + ([] if memfast_old() else [
        '-Wl,--wrap=memcpy,--wrap=memmove,--wrap=memset,--wrap=memcmp',
        '-Wl,-u,__wrap_memcpy'
    ])
# Every call of these in the game goes to fastsqrt.c's wraps, which call
# newlib's unless the fast square roots are switched on.
FASTSQRT_WRAPPED = ('sqrtf', 'sqrt', '__ieee754_sqrtf', '__ieee754_sqrt')
FASTSQRT_LINK = ['-Wl,' + ','.join('--wrap=' + f for f in FASTSQRT_WRAPPED)]
XIWL_LIBS = ['-lwiikeyboard', '-laesnd', '-lasnd']


def xiwl(jobs=None):
    """xiwl's libraries as build/wii/xiwl/libxiwl_<name>.a, a link group."""
    out = OUT / 'xiwl'
    out.mkdir(parents=True, exist_ok=True)
    archives = []
    for lib, srcs in XIWL:
        by_flags = {}
        for src in srcs:
            by_flags.setdefault(tuple(xiwl_flags(lib, src)), []).append(src)
        made = {}
        for f, group in by_flags.items():
            paths = ['third_party/xiwl/' + g for g in group]
            made.update(
                zip(
                    group,
                    compile_many(paths,
                                 'xiwl-' + lib,
                                 jobs=jobs,
                                 cc=(tc.tool('gcc'), f),
                                 quiet=True)))
        objs = [made[src] for src in srcs]
        a = out / f'libxiwl_{lib}.a'
        if a.exists():
            a.unlink()
        run([tc.tool('ar'), 'rcs', a] + objs)
        archives.append(str(a))
    print(f'xiwl: {sum(len(s) for _, s in XIWL)} files', flush=True)
    return ['-Wl,--start-group'] + archives + ['-Wl,--end-group']


# --- the game and its launcher ---------------------------------------------
# mbedtls' time and entropy come from mbedtls_wii.c (mbedtls_config.h).
MBEDTLS_CONFIG = [
    '-I' + (ROOT / PLAT).as_posix(),
    '-DTF_PSA_CRYPTO_USER_CONFIG_FILE=<mbedtls_config.h>',
    '-DMBEDTLS_USER_CONFIG_FILE=<mbedtls_config.h>'
]


def desktop_tools():
    """build.py, build_posix.py and thirdparty.py, the last on devkitPPC.

    thirdparty.py reads its compilers and output folder when imported.
    """
    os.environ['XI_CC'] = Path(tc.tool('gcc')).as_posix()
    os.environ['XI_CXX'] = Path(tc.tool('g++')).as_posix()
    os.environ['XI_AR'] = Path(tc.tool('ar')).as_posix()
    os.environ['XI_TP_DIR'] = str(OUT / 'third_party')
    ogc = '-I' + (tc.LIBOGC / 'include').as_posix()
    os.environ['XI_TP_CFLAGS'] = ' '.join(
        MACHDEP + ['-O2', '-ffunction-sections', ogc] +
        [shlex.quote(f) for f in MBEDTLS_CONFIG])
    os.environ.update({
        k: v for k, v in tc.env().items() if k in ('DEVKITPRO', 'DEVKITPPC')
    })
    import build_posix  # pylint: disable=import-outside-toplevel
    import thirdparty  # pylint: disable=import-outside-toplevel
    return build_posix, thirdparty


# HorizonXI's game updates on the console: its update list, a BitTorrent
# client for its zips and the unpacking. The launcher links it.
UPDATE_SOURCES = [
    f'{PLAT}/update/{f}.c' for f in ('xiupdate', 'xu_util', 'xu_inflate',
                                     'xu_zip', 'xu_net', 'xu_bt')
]
# The card's boot.dol: menus on GX, settings.ini, the updater and the game's
# start. libogc, libfat, wiiuse and mbedtls, not xiwl nor the game's code.
LAUNCHER_APP = [
    f'{PLAT}/launcher/{f}'
    for f in ('launcher_main.c', 'launcher_wii.c', 'launcher_core.c',
              'launcher_update.c', 'font_bin.S')
] + [
    f'{PLAT}/{f}' for f in ('net_stream.c', 'loader/go.S', 'dvm_cache_fix.c',
                            'net_wii.c', 'mbedtls_wii.c')
]


def launcher_app(a):
    """build/wii/xi-launcher.dol, the card's boot.dol."""
    tc.require()
    OUT.mkdir(parents=True, exist_ok=True)
    _, thirdparty = desktop_tools()
    thirdparty.build('mbedtls')
    tls = thirdparty.flags('mbedtls') + MBEDTLS_CONFIG
    font_bin = (ROOT / PLAT / 'launcher/font.bin').as_posix()
    font = ['-DXI_LFONT_BIN="' + font_bin + '"']
    objs = compile_many(
        LAUNCHER_APP + UPDATE_SOURCES, 'launcher-app',
        tls + font + ['-DXI_LAUNCHER_APP', '-DXI_UPDATE_TLS', '-Wall'],
        jobs_of(a), '-Os')
    elf, dol = OUT / 'xi-launcher.elf', OUT / 'xi-launcher.dol'
    run([tc.tool('gcc'), '-g'] + MACHDEP +
        ['-Wl,--gc-sections', '-Wl,-Map,' + str(OUT / 'xi-launcher.map')] +
        objs + [
            '-L' + str(tc.PORTLIBS / 'lib'), '-L' + str(tc.LIBOGC / 'lib/wii'),
            thirdparty.archive('mbedtls'), '-lwiiuse', '-lbte', '-lfat',
            '-logc', '-lm', '-o', elf
        ])
    elf_to_dol(elf, dol)
    print('built', dol, f'({dol.stat().st_size / 1e3:.0f} KB)')
    return dol


# What host64 needs on the Wii beside the shared sources.
GAME_WII = [
    f'{PLAT}/{f}'
    for f in ('main_wii.c', 'pads_wii.c', 'sdl_wii.c', 'net_wii.c',
              'mbedtls_wii.c', 'fastsqrt.c', 'arenas_wii.c',
              'tests/wii_pager_test.c')
] + ['runtime/portable/memsites.c', 'runtime/portable/codesets.c']
# The Wii's native versions of hot game functions and its GX drawing of the
# zone and the characters (host/*.inc come in through host64.c).
GAME_HOST = [
    f'host/{f}.c' for f in ('calclight', 'envfast', 'ftol', 'gxchars',
                            'gxchars_core', 'gxworld', 'gxzone', 'gxzone_core',
                            'kzdraw', 'kzpose', 'kzpose_core', 'kzpose_fast',
                            'kzpose_trace', 'mathfast', 'uifast', 'uipkt')
]
# The GX graphics back end and what it reads the game's frames with.
GAME_GFX = [
    'runtime/portable/gfx/gfx_gx.c', 'runtime/portable/gfx/gx_native.c',
    'runtime/portable/gfx/gx_nui.c', f'{PLAT}/efb_probe.c',
    f'{PLAT}/zone_time.c'
]
# The crowd's profile-ordered layout. XI_WII_LAYOUT=none links in the
# default order.
DEFAULT_LAYOUT = f'{PLAT}/layout/crowd-c347.ld'


def translate():
    """Translates the game for the Wii, on this machine (not in Docker).

    The recompiler needs pefile and capstone, which devkitPro's image lacks.
    """
    try:
        import build  # pylint: disable=import-outside-toplevel
        import build_posix as bp  # pylint: disable=import-outside-toplevel
    except ImportError as e:
        raise SystemExit(f'translate: {e}; use the Python the desktop build '
                         'uses') from e
    if build.BUILD is None:
        raise SystemExit('prepare the game first: python3 tools/prepare.py '
                         '--game "<FINAL FANTASY XI folder>"')
    os.environ['XI_TRANSLATE_WII'] = '1'
    build.write_build_h()
    build.recomp(GEN_ALL, ['--all'])
    bp.run([
        sys.executable, 'recomp/recomp.py', '--meta', build.FFXI_META,
        '--image', bp.GEN_FFXI_IMAGE, '--retail', build.FFXI_RETAIL, '--module',
        'ffxi', '--out', GEN_FFXI, '--all'
    ])


def layout_of(a):
    """The .text order file host links with, or None."""
    layout = getattr(a, 'layout', None) or os.environ.get('XI_WII_LAYOUT')
    if layout == 'none':
        return None
    if layout:
        return layout
    if (ROOT / DEFAULT_LAYOUT).is_file():
        return DEFAULT_LAYOUT
    print(f'{DEFAULT_LAYOUT}: missing, linking in the default order')
    return None


def layout_link(order):
    """Link options that put .text's functions in order's order first.

    The same objects, only the link changes. xi_wii_layout, the order's
    hash, tells the program and wii_layout.py's compare which link it is.
    """
    import wii_layout  # pylint: disable=import-outside-toplevel
    path = Path(order)
    if not path.is_absolute():
        path = ROOT / path
    if not path.is_file():
        raise SystemExit(f'{order}: no such order file (tools/wii_layout.py '
                         'order writes one)')
    # -Xlinker keeps the path one argument, a comma in it too.
    return path, [
        '-Xlinker', '--section-ordering-file=' + str(path),
        f'-Wl,--defsym={wii_layout.TAG}={wii_layout.tag_value(path):#x}'
    ]


def fp_exact():
    """XI_WII_FP_EXACT=1: everything compiled with -ffp-contract=off.

    GNU C contracts by default, so the Broadway fuses a product and its add
    into one fmadd, rounded once where the x87 rounds twice. A native
    rewrite's dry check that compares floats bit for bit runs on this DOL;
    the default one is what is measured.
    """
    return os.environ.get('XI_WII_FP_EXACT') == '1'


def host(a):
    """build/wii/xi-on-anything.dol from the Wii's translation, and the
    launcher."""
    tc.require()
    OUT.mkdir(parents=True, exist_ok=True)
    launcher_app(a)
    bp, thirdparty = desktop_tools()
    gen_all = bp.generated(GEN_ALL.split('/')[1])
    gen_ffxi = bp.generated(GEN_FFXI.split('/')[1])
    if not gen_all or not gen_ffxi or not (ROOT / 'generated/build.h').exists():
        raise SystemExit('no Wii translation in generated/: run '
                         'tools/build_wii.py host without --no-translate')
    jobs = jobs_of(a)
    tag = '-fpexact' if fp_exact() else ''
    fpx = ['-ffp-contract=off', '-DXI_WII_FP_EXACT'] if fp_exact() else []
    thirdparty.build('mbedtls')
    tls = thirdparty.flags('mbedtls') + MBEDTLS_CONFIG
    incs = inc('runtime/portable/winapi', 'runtime/portable/gfx', 'host',
               'third_party/sdl3/include')
    skip = set(bp.GFX_SOURCES) | {'host/discord.c'}
    gfx = sorted(
        set(GAME_GFX) | {
            p.relative_to(ROOT).as_posix()
            for p in (ROOT / 'runtime/portable/gfx').glob('gfx_gx_*.c')
        })
    gfx = [s for s in gfx if (ROOT / s).exists()]
    hosts = [s for s in bp.HOST_SOURCES if s not in skip
            ] + gfx + GAME_HOST + ['host/addons_none.c']
    # Ours first: their errors show in seconds, the translation's take a while.
    objs = compile_many(bp.PORTABLE + hosts, 'host' + tag,
                        incs + tls + xiwl_inc() + ['-Dmain=xi_host_main'] + fpx,
                        jobs)
    entry = [s for s in WII if not s.endswith('dvm_cache_fix.c')]
    objs += compile_many(entry + GAME_WII, 'entry' + tag,
                         incs + tls + xiwl_inc() + ['-DXI_WII_XIWL'] + fpx,
                         jobs)
    # RD is the constant 0 in FFXiMain's translation, so the runtime refuses
    # an image off its base. There is no separate RD build. FFXi.dll's
    # translation has its own base.
    for gen, part, rd in ((GEN_ALL, gen_all, ['-DXI_RD_ZERO']), (GEN_FFXI,
                                                                 gen_ffxi, [])):
        objs += compile_many(part,
                             gen.replace('generated/', 'gen-') + tag,
                             ['-I' + str(ROOT / gen), '-w', '-Os'] + rd + fpx,
                             jobs)
    layout = layout_of(a)
    order, ordered = layout_link(layout) if layout else (None, [])
    name = 'xi-on-anything' + tag
    dol = link_dol(objs,
                   name, [thirdparty.archive('mbedtls')] + xiwl(jobs) +
                   XIWL_LIBS + LIBS,
                   link=XIWL_LINK + FASTSQRT_LINK + ordered,
                   relocs=True)
    if order:
        import wii_layout  # pylint: disable=import-outside-toplevel
        n, found, want, lead, lead_bytes, start = wii_layout.placed(
            order, OUT / (name + '.map'))
        print(f'layout {order.name}: {lead} of the {want} sections its '
              f'{found} lines name (of {n}) first in .text '
              f'({lead_bytes / 1024:.0f} KB from {start:#x})')
        if lead != want:
            raise SystemExit('layout: the link did not put the order\'s '
                             f'sections first ({lead} of {want})')
    return dol


# --- the runtime on big-endian PowerPC Linux, away from the console ---------
def be_tools(what):
    """(cc, qemu) for a --be build, or exits naming what is missing."""
    cc, qemu = tc.linux_cc(), tc.qemu()
    missing = [
        n for n, p in (('a powerpc-linux-gnu GCC (XI_PPC_LINUX_CC)', cc),
                       ('qemu-ppc (XI_QEMU_PPC)', qemu)) if not p
    ]
    if missing:
        raise SystemExit(what + ' needs ' + ' and '.join(missing) +
                         '. On Debian '
                         'or Ubuntu: apt install gcc-powerpc-linux-gnu '
                         'qemu-user')
    return cc, qemu


def host_cc():
    return (os.environ.get('CC') or shutil.which('cc') or shutil.which('gcc') or
            'gcc')


# Include folders for the tests, which build pieces of the runtime and the
# port on this computer.
TEST_INC = [
    'runtime', 'runtime/portable', 'runtime/portable/winapi',
    'runtime/portable/gfx', PLAT, 'host', 'generated', 'third_party/stb',
    'third_party/sdl3/include'
]

# The port's declarations in shared headers. On a big-endian host the
# guest's accesses swap, as on the Wii. On macOS, ucontext needs _XOPEN_SOURCE.
HOST_TEST = ['-DXI_WII_HOST_TEST'
            ] + (['-D_XOPEN_SOURCE=700', '-D_DARWIN_C_SOURCE']
                 if sys.platform == 'darwin' else [])


def inc(*dirs):
    return ['-I' + str(ROOT / d) for d in dirs]


def be_flags():
    # The Wii's guest window is flat from 0, so the program sits above it.
    # The shared code's Wii side, for its byte order.
    return [
        '-O2', '-std=gnu11', '-fno-strict-aliasing', '-D_GNU_SOURCE',
        '-DFFXI_FLAT_GUEST', '-DXI_WII_TRANSLATION', '-DXI_WII_HOST_TEST'
    ] + inc('runtime', 'runtime/portable', 'runtime/portable/winapi',
            'generated', 'third_party/stb', 'third_party/sdl3/include')


def be_boot(a):
    """The game's start-up and its GameMain object under qemu-ppc."""
    import build_posix as bp  # pylint: disable=import-outside-toplevel
    cc, qemu = be_tools('be-boot')
    gen = bp.generated(GEN_ALL.split('/')[1])
    if not gen:
        raise SystemExit('no Wii translation in generated/: run '
                         'tools/build_wii.py host first')
    jobs, base = jobs_of(a), be_flags()
    objs = compile_many(gen,
                        'be-boot-all',
                        ['-I' + str(ROOT / GEN_ALL), '-w', '-DXI_RD_ZERO'],
                        jobs,
                        cc=(cc, base))
    objs += compile_many(bp.PORTABLE + ['tests/runtime/boot64.c'],
                         'be-boot', [],
                         jobs,
                         cc=(cc, base))
    out = OUT / 'be-boot'
    out.mkdir(parents=True, exist_ok=True)
    exe = out / 'boot64_ppc'
    run([cc, '-static', '-o', exe] + objs +
        ['-Wl,-Ttext-segment=0x60000000', '-lm', '-lpthread'])
    game = a.game or os.environ.get('FFXI_GAME')
    if not game:
        print(f'built {exe} (run it with --game <FINAL FANTASY XI folder>)')
        return
    r = subprocess.run(
        [qemu,
         str(exe),
         str(ROOT / 'generated/FFXiMain.retail.dll'), game],
        cwd=ROOT,
        check=False)
    if r.returncode:
        raise SystemExit(f'be-boot: exit {r.returncode}')


def be_host(a):
    """host64 itself under qemu-ppc, for the replay or a server."""
    cc, qemu = be_tools('be-host')
    ar = shutil.which(os.environ.get('XI_PPC_LINUX_AR', 'powerpc-linux-gnu-ar'))
    if not ar:
        raise SystemExit('be-host needs powerpc-linux-gnu-ar '
                         '(XI_PPC_LINUX_AR)')
    # mbedtls, for a server's sign-in, by the same compiler.
    os.environ['XI_CC'], os.environ['XI_AR'] = cc, ar
    os.environ['XI_TP_DIR'] = str(OUT / 'be-third_party')
    import build_posix as bp  # pylint: disable=import-outside-toplevel
    import thirdparty  # pylint: disable=import-outside-toplevel
    gen_all = bp.generated(GEN_ALL.split('/')[1])
    gen_ffxi = bp.generated(GEN_FFXI.split('/')[1])
    if not gen_all or not gen_ffxi:
        raise SystemExit('no Wii translation in generated/: run '
                         'tools/build_wii.py host first')
    thirdparty.build('mbedtls')
    jobs, base = jobs_of(a), be_flags()
    skip = set(bp.GFX_SOURCES) | {'host/discord.c'}
    hosts = [s for s in bp.HOST_SOURCES if s not in skip] + [
        'runtime/portable/gfx/gfx_null.c', f'{PLAT}/sdl_wii.c',
        'host/addons_none.c', 'runtime/portable/memsites.c'
    ]
    objs = compile_many(bp.PORTABLE + hosts,
                        'be-host',
                        thirdparty.flags('mbedtls') +
                        inc('runtime/portable/gfx', 'host', PLAT),
                        jobs,
                        cc=(cc, base))
    objs += compile_many(gen_all,
                         'be-boot-all',
                         ['-I' + str(ROOT / GEN_ALL), '-w', '-DXI_RD_ZERO'],
                         jobs,
                         cc=(cc, base))
    objs += compile_many(gen_ffxi,
                         'be-host-ffxi', ['-I' + str(ROOT / GEN_FFXI), '-w'],
                         jobs,
                         cc=(cc, base))
    out = OUT / 'be-host'
    out.mkdir(parents=True, exist_ok=True)
    exe = out / 'host64_ppc'
    run([cc, '-static', '-o', exe] + objs + [
        thirdparty.archive('mbedtls'), '-Wl,-Ttext-segment=0x60000000', '-lm',
        '-lpthread'
    ])
    # The client tools/replay.py starts: the program under qemu-ppc.
    sh = out / 'host64_ppc.sh'
    sh.write_text('#!/bin/sh\nexec ' + shlex.join([qemu, str(exe)]) + ' "$@"\n')
    sh.chmod(0o755)
    print(f'built {exe} ({exe.stat().st_size / 1e6:.1f} MB); the client to '
          f'run: {sh}')


# --- tests on this computer --------------------------------------------------
class Plat:
    """Where a test runs: this computer, or with --be qemu-ppc."""

    def __init__(self, a, what, ppc_arch=('-mcpu=750',)):
        self.be = bool(getattr(a, 'be', False))
        if self.be:
            self.cc, qemu = be_tools(what + ' --be')
            self.name, self.link, self.runner = 'ppc', ['-static'], [qemu]
            self.arch = list(ppc_arch)
        else:
            self.cc, self.name, self.link, self.runner = (host_cc(), 'host', [],
                                                          [])
            self.arch = []

    def go(self, exe, args=(), **kw):
        """Runs exe, its output captured."""
        kw.setdefault('timeout', 3600)
        return subprocess.run(self.runner + [str(exe)] + [str(x) for x in args],
                              capture_output=True,
                              text=True,
                              check=False,
                              **kw)


def show(r, what, tail=6000):
    """Prints a run's output; exits if it failed."""
    print(r.stdout[-tail:], end='', flush=True)
    if r.returncode:
        print(r.stderr[-3000:], file=sys.stderr)
        raise SystemExit(f'{what}: failed')


def c_test(name,
           srcs,
           inc_dirs=(PLAT,),
           libs=(),
           args=(),
           be=False,
           same=False):
    """srcs as one program on this computer and run; with be also under
    qemu-ppc. same: the two runs must print the same lines."""
    out = OUT / name
    out.mkdir(parents=True, exist_ok=True)
    common = ['-O2', '-std=gnu11'] + WARN + inc(*inc_dirs) + list(srcs)
    exe = out / name.replace('-', '_')
    run([host_cc()] + common + ['-o', exe] + list(libs))
    here = run([exe] + list(args), stdout=subprocess.PIPE, text=True).stdout
    print(here, end='')
    if not be:
        return
    cc, qemu = be_tools(name + ' --be')
    run([cc, '-static'] + common + ['-o', str(exe) + '_ppc'] + list(libs))
    there = run([qemu, str(exe) + '_ppc'] + list(args),
                stdout=subprocess.PIPE,
                text=True).stdout
    if same and here != there:
        raise SystemExit(f'{name} --be: the lines differ between this '
                         'computer and big-endian PowerPC')
    print(f'{name} --be: passed on big-endian PowerPC too')


def slots_test(a):
    """The pager's kept swap file: groups and slots."""
    del a
    c_test('slots-test', [f'{TESTS}/wii_swap_slots_test.c'])


def reuse_test(a):
    """The pager's reuse distances against a list and LRU pools."""
    del a
    c_test('reuse-test', [f'{TESTS}/wii_reuse_test.c'])


def logbehind_test(a):
    """The card's log written off the game's thread."""
    del a
    c_test('logbehind-test', [f'{TESTS}/wii_log_behind_test.c'],
           libs=['-lpthread'])


def clean_test(a):
    """The pager's write-behind cleaner and a model of its clock."""
    del a
    c_test('clean-test', [f'{TESTS}/wii_clean_test.c'])
    run([sys.executable, f'{TESTS}/wii_clean_diag_test.py'])


def datfree_test(a):
    """The DATs read by whole sectors and freed heap blocks' pages."""
    del a
    c_test('datfree-test', [f'{TESTS}/wii_datfree_test.c'])


def ps2eng_test(a):
    """The PS2 client's engine behaviours' decisions."""
    del a
    c_test('ps2eng-test', [f'{TESTS}/ps2eng_test.c'], ['host'], ['-lm'])


def dispobj_test(a):
    """The PS2's object cap: the cap, the draw state, the nearest."""
    c_test('dispobj-test', [f'{TESTS}/dispobj_test.c'], ['host'], be=a.be)


def resfree_test(a):
    """A resource freed at its last release, against a model."""
    c_test('resfree-test', [f'{TESTS}/resfree_test.c'], ['host'],
           be=a.be,
           same=True)


def ticks_test(a):
    """The time base in ns with no 64-bit divide."""
    c_test('ticks-test', [f'{TESTS}/ticks_ns_test.c'], be=a.be)


def launcher_test(a):
    """The launcher's settings, arguments, menus, font and game check."""
    c_test('launcher-test',
           [f'{TESTS}/wii_launcher_test.c', f'{PLAT}/launcher/launcher_core.c'],
           [f'{PLAT}/launcher'],
           be=a.be)


def net_ring_test(a):
    """The log stream's ring against a model of the listener, then
    wii_net_run.py's listener on what the test sent."""
    out = OUT / 'net-ring-test'
    dumps = []
    for tag in ('', '_ppc') if a.be else ('',):
        dump = out / ('dump' + tag)
        shutil.rmtree(dump, ignore_errors=True)
        dump.mkdir(parents=True)
        dumps.append(dump)
    c_test('net-ring-test', [f'{TESTS}/wii_net_ring_test.c'],
           args=['--dump', dumps[0]])
    run([sys.executable, f'{TESTS}/wii_net_ring_listener_test.py', dumps[0]])
    if not a.be:
        return
    cc, qemu = be_tools('net-ring-test --be')
    exe = out / 'net_ring_test_ppc'
    run([cc, '-static', '-O2', '-std=gnu11'] + WARN + inc(PLAT) +
        [f'{TESTS}/wii_net_ring_test.c', '-o', exe])
    run([qemu, exe, '--dump', dumps[1]])
    run([sys.executable, f'{TESTS}/wii_net_ring_listener_test.py', dumps[1]])
    for p in sorted(dumps[0].rglob('*')):
        rel = p.relative_to(dumps[0])
        if p.is_file() and p.read_bytes() != (dumps[1] / rel).read_bytes():
            raise SystemExit(f'net-ring-test --be: {rel} differs on '
                             'big-endian PowerPC')
    print('net-ring-test --be: the same connections on both')


def levers_test(a):
    """The levers' parsers, A/B schedule and figures, then lever_ab.py and
    crowd_median.py on a simulated run."""
    out = OUT / 'levers-test'
    dirs = ['host', PLAT, 'runtime/portable', 'runtime/portable/gfx']
    c_test('levers-test', [f'{TESTS}/levers_test.c'],
           dirs, ['-lm'],
           args=['--log', out / 'simulated.log'])
    run([sys.executable, f'{TESTS}/lever_ab_test.py', out / 'simulated.log'])
    run([sys.executable, f'{TESTS}/crowd_median_test.py'])
    if not a.be:
        return
    cc, qemu = be_tools('levers-test --be')
    exe = out / 'levers_test_ppc'
    run([cc, '-static', '-O2', '-std=gnu11'] + WARN + inc(*dirs) +
        [f'{TESTS}/levers_test.c', '-o', exe, '-lm'])
    run([qemu, exe, '--log', out / 'simulated_ppc.log'])
    if ((out / 'simulated.log').read_bytes()
            != (out / 'simulated_ppc.log').read_bytes()):
        raise SystemExit('levers-test --be: the simulated run differs on '
                         'big-endian PowerPC')
    print('levers-test --be: the same simulated run on both')


# FFXI_WII_WIDESCREEN and WL_XB_WIDE (the host's stand-in for the
# console's setting), and the 16:9 decision each pair must give.
PAD_WIDE = ((None, None, 0), ('0', None, 0), ('1', None, 1), (None, '1', 1),
            ('0', '1', 0), ('2', '1', 1), ('2', None, 0))
# FFXI_WII_WIDESCREEN and FFXI_WII_WIDE_KEEP_KB, and the KB kept.
PAD_KEEP = (('1', None, 448), ('0', None, 0), ('1', '0', 0), ('1', '1000', 960),
            ('0', '1000', 0), ('1', '99999', 8192))


def pad_test(a):
    """The Wii Remote and Classic Controller as SDL's gamepad and mouse,
    and the 16:9 decision under each setting."""
    out = OUT / 'pad-test'
    c_test('pad-test', [f'{TESTS}/wii_pad_test.c'],
           [PLAT, 'third_party/sdl3/include'], ['-lm'],
           be=a.be)
    exes = [[out / 'pad_test']]
    if a.be:
        exes.append([tc.qemu(), str(out / 'pad_test') + '_ppc'])
    names = ('FFXI_WII_WIDESCREEN', 'WL_XB_WIDE', 'FFXI_WII_WIDE_KEEP_KB')
    for exe in exes:
        for mode, rows, keys in (('wide', PAD_WIDE, names[:2]),
                                 ('keep', PAD_KEEP, names[::2])):
            for first, second, want in rows:
                env = {k: v for k, v in os.environ.items() if k not in names}
                for k, v in zip(keys, (first, second)):
                    if v is not None:
                        env[k] = v
                r = subprocess.run([str(x) for x in exe] +
                                   [mode, str(want)],
                                   env=env,
                                   capture_output=True,
                                   text=True,
                                   check=False)
                print(r.stdout.strip())
                if r.returncode:
                    raise SystemExit(f'pad-test: 16:9\'s {mode} is not as '
                                     'expected')
    print('pad-test: passed')


def update_test(a):
    """The game updater on this computer: its parsers, hashes and zips,
    then whole updates against a local swarm, cut and resumed."""
    out = OUT / 'update-test'
    out.mkdir(parents=True, exist_ok=True)
    srcs = ['-O2', '-std=gnu11'] + WARN + [
        '-D_GNU_SOURCE'
    ] + inc(f'{PLAT}/update') + UPDATE_SOURCES + [f'{TESTS}/update_test.c']
    if sys.platform == 'darwin':
        # The Wii's thread-local hooks are weak, and none are here. Apple's
        # linker wants such a symbol named.
        srcs += ['-Wl,-U,_xi_tls_thread_init', '-Wl,-U,_xi_tls_thread_exit']
    if a.live:
        import thirdparty  # pylint: disable=import-outside-toplevel
        thirdparty.build('mbedtls')
        exe = out / 'update_test_tls'
        run([host_cc()] + srcs + ['-DXI_UPDATE_TLS'] +
            thirdparty.flags('mbedtls') +
            ['-o', exe, thirdparty.archive('mbedtls'), '-lpthread'])
        run([sys.executable, f'{TESTS}/update_test.py', '--live', out, exe])
        return
    exe = out / 'update_test'
    run([host_cc()] + srcs + [
        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-o', exe,
        '-lpthread'
    ])
    run([sys.executable, f'{TESTS}/update_test.py', out, exe])
    if a.be:
        cc, qemu = be_tools('update-test --be')
        run([cc, '-static'] + srcs +
            ['-o', out / 'update_test_ppc', '-lpthread'])
        run([
            sys.executable, f'{TESTS}/update_test.py', out / 'be', qemu,
            out / 'update_test_ppc'
        ])
        print('update-test --be: passed on big-endian PowerPC too')


def nettools_test(a):
    """wii_net_run.py and wii_boot_check.py on loopback sockets."""
    del a
    run([sys.executable, f'{TESTS}/wii_net_run_test.py'])
    run([sys.executable, f'{TESTS}/wii_boot_check_test.py'])


def dvm_test(a):
    """libdvm's disc cache: the cases pass against dvm_cache_fix.c and fail
    with the fix undone and, under qemu-ppc, against libfat.a's own."""
    del a
    out = OUT / 'dvm-test'
    out.mkdir(parents=True, exist_ok=True)
    common = ['-O2', '-std=gnu11'] + WARN + [f'{TESTS}/wii_dvm_cache_test.c']
    run([host_cc()] + common + ['-o', out / 'dvm_fix'])
    run([host_cc()] + common +
        ['-DDVM_CACHE_UPSTREAM_BUG', '-o', out / 'dvm_bug'])
    run([out / 'dvm_fix'])
    run([out / 'dvm_bug', 'fail'])
    cc, qemu = tc.linux_cc(), tc.qemu()
    libfat = tc.LIBOGC / 'lib/wii/libfat.a' if tc.LIBOGC else None
    if not cc or not qemu or not libfat or not libfat.exists():
        print('dvm-test: no powerpc-linux-gnu GCC, qemu-ppc or libogc: '
              'libfat.a\'s own dvm_cache.o not tried')
        return
    run([tc.tool('ar'), 'x', libfat, 'dvm_cache.o'], cwd=out)
    run([cc, '-static'] + common +
        ['-DXI_DVM_LIBFAT', out / 'dvm_cache.o', '-o', out / 'dvm_libfat_ppc'])
    run([cc, '-static'] + common + ['-o', out / 'dvm_fix_ppc'])
    run([qemu, out / 'dvm_libfat_ppc', 'fail'])
    run([qemu, out / 'dvm_fix_ppc'])
    print('dvm-test: the fix passes on both; libfat.a\'s cache fails')


def be_test(a):
    """The runtime's byte order: the same lines here and under qemu-ppc."""
    del a
    cc, qemu = be_tools('be-test')
    out = OUT / 'be-test'
    out.mkdir(parents=True, exist_ok=True)
    common = [
        '-O2', '-std=gnu11', '-fno-strict-aliasing', '-DRT_GUEST_WINDOW',
        '-DXI_WII_HOST_TEST'
    ] + inc('runtime', 'runtime/portable') + [f'{TESTS}/be_test.c']
    run([host_cc()] + common + ['-o', out / 'be_test_host', '-lm'])
    run([cc, '-static'] + common + ['-o', out / 'be_test_ppc', '-lm'])
    ref = subprocess.run([str(out / 'be_test_host')],
                         capture_output=True,
                         text=True,
                         cwd=ROOT,
                         check=False)
    ppc = subprocess.run([qemu, str(out / 'be_test_ppc')],
                         capture_output=True,
                         text=True,
                         cwd=ROOT,
                         check=False)
    (out / 'host.txt').write_text(ref.stdout)
    (out / 'ppc.txt').write_text(ppc.stdout)
    print(ppc.stdout[-3000:], end='')
    x, y = ref.stdout.splitlines(), ppc.stdout.splitlines()
    differ = [(p, q) for p, q in zip(x, y) if p != q]
    for p, q in differ[:20]:
        print(f'  host: {p}\n  ppc:  {q}', file=sys.stderr)
    if len(x) != len(y) or differ:
        raise SystemExit(f'be-test: {len(differ)} lines differ ({len(x)} '
                         f'against {len(y)})')
    if ref.returncode or ppc.returncode:
        raise SystemExit(f'be-test: a check failed (exit {ref.returncode} '
                         f'here, {ppc.returncode} on PowerPC)')
    print(f'be-test: {len(x)} lines, the same on both')


def gheap_test(a):
    """The size-class free path through gheap_alloc and free, with a
    poisoning pager and with none. Linux only: the guest is flat from 0."""
    out = OUT / 'gheap-test'
    out.mkdir(parents=True, exist_ok=True)
    cc, link, runner = host_cc(), [], []
    if a.be:
        cc, qemu = be_tools('gheap-test --be')
        # Without PIC's .got2, --gc-sections drops runtime.c's image code,
        # which needs a translation's symbols.
        link = ['-static', '-fno-pie', '-Wl,-Ttext-segment=0x60000000']
        runner = [qemu]
    base = ['-O2', '-std=gnu11', '-D_GNU_SOURCE', '-DFFXI_FLAT_GUEST'
           ] + inc('runtime', 'runtime/portable', PLAT)
    # plat_posix.c's FFXI_WII side is libogc's; the flat window is its
    # FFXI_FLAT_GUEST side.
    plat = out / ('plat_posix' + ('-ppc' if a.be else '') + '.o')
    run([cc] + base + ['-c', 'runtime/portable/plat_posix.c', '-o', plat])
    srcs = base + ['-DFFXI_WII', '-ffunction-sections', '-Wl,--gc-sections'] + [
        f'{TESTS}/wii_gheap_test.c', 'runtime/portable/gwin.c',
        'runtime/portable/gthread.c', 'runtime/portable/memsites.c',
        str(plat), 'runtime/runtime.c', '-lpthread'
    ]
    for no_pager in (False, True):
        exe = out / ('gheap' + ('-ppc' if a.be else '') +
                     ('-no-pager' if no_pager else ''))
        run([cc] + (['-DTEST_NO_PAGER'] if no_pager else []) + srcs + link +
            ['-o', exe])
        if not no_pager:
            off, on = (run(runner + [exe, v, 'realloc-bytes'],
                           stdout=subprocess.PIPE).stdout for v in ('0', '1'))
            if off != on:
                raise SystemExit('gheap-test: a grow in place shows other '
                                 'bytes with discard on')
            print(f'gheap-test: {len(off)} bytes after a grow in place, the '
                  'same with discard on and off')
        for value in ['1'] if no_pager else ['unset', '0', 'invalid', '1']:
            run(runner + [exe, value])


def lookup_test(a):
    """rt_lookup_any's cache of targets with no translation against the
    uncached lookup."""
    p = Plat(a, 'lookup-test')
    out = OUT / f'lookup-test-{p.name}'
    out.mkdir(parents=True, exist_ok=True)
    # The negative cache is the Wii's alone.
    base = ['-O2', '-std=gnu11', '-fno-strict-aliasing', '-DFFXI_WII'] + inc(
        'runtime', 'runtime/portable') + p.arch
    objs = compile_many([f'{TESTS}/wii_lookup_test.c', 'runtime/runtime.c'],
                        f'lookup-test-{p.name}',
                        cc=(p.cc, base + ['-Wall', '-Wextra']),
                        quiet=True)
    exe = out / 'wii_lookup_test'
    run([p.cc] + p.link + ['-o', exe] + objs + ['-lm', '-lpthread'])
    show(p.go(exe), f'lookup-test ({p.name})')


# Linked with the real d3d8.c and the null back end, its draws recorded.
GFX_RECORD_WRAPS = ('gfx_tex_create', 'gfx_tex_destroy', 'gfx_set_targets',
                    'gfx_clear', 'gfx_draw')


def runtime_test_flags(p, extra=()):
    return [
        '-O2', '-std=gnu11', '-g', '-D_GNU_SOURCE', '-DRT_GUEST_WINDOW',
        '-fno-strict-aliasing'
    ] + HOST_TEST + list(extra) + (p.arch if p.be else ['-fPIE']) + inc(
        *TEST_INC) + ['-I' + str(XIWL_DIR), '-DWL_HITCLOCK_NONE']


def runtime_sources(*more):
    import build_posix as bp  # pylint: disable=import-outside-toplevel
    return bp.PORTABLE + [
        'runtime/portable/winapi/user32.c', 'runtime/portable/winapi/input.c',
        'runtime/portable/memsites.c', 'runtime/portable/winapi/dsound.c'
    ] + list(more) + [f'{PLAT}/sdl_wii.c']


def d3d8ui_test(a):
    """d3d8.c's menus' target and its interface as batches: FFXI's frame
    replayed through d3d8.c onto a back end that records it, in each mode."""
    p = Plat(a, 'd3d8ui-test')
    out = OUT / f'd3d8ui-test-{p.name}'
    out.mkdir(parents=True, exist_ok=True)
    srcs = runtime_sources('runtime/portable/winapi/d3d8.c',
                           'runtime/portable/gfx/gfx_null.c')
    objs = compile_many(srcs + [f'{TESTS}/wii_d3d8ui_test.c'],
                        f'd3d8ui-test-{p.name}',
                        cc=(p.cc, runtime_test_flags(p)))
    exe = out / 'wii_d3d8ui_test'
    wraps = ','.join('--wrap=' + f for f in GFX_RECORD_WRAPS)
    run([p.cc] + (p.link or ['-pie']) + ['-o', exe] + objs +
        ['-Wl,' + wraps, '-lm', '-lpthread'])
    modes = [(d, z, b)
             for b in ('0', '1')
             for d, z in (('0', '1'), ('0', '0'), ('1', '0'), ('1', '1'),
                          ('2', '0'))]
    for direct, depth, batch in modes + [('0', '1', None)]:
        env = {k: v for k, v in os.environ.items() if k != 'FFXI_UI_BATCH'}
        env.update(FFXI_UI_DIRECT=direct, FFXI_UI_DEPTH=depth)
        mode = f'FFXI_UI_DIRECT={direct} FFXI_UI_DEPTH={depth} '
        if batch is None:
            mode += 'FFXI_UI_BATCH unset (off off the Wii)'
        else:
            env['FFXI_UI_BATCH'] = batch
            mode += f'FFXI_UI_BATCH={batch}'
        r = p.go(exe, env=env, cwd=out, timeout=1800)
        # The verdict is the last line; stderr has d3d8.c's own log.
        lines = r.stdout.strip().splitlines()
        print(f'{mode}: ' + (lines[-1] if lines else '(no output)'))
        if r.returncode:
            print(r.stdout[-6000:] + r.stderr[-3000:], file=sys.stderr)
            raise SystemExit(f'd3d8ui-test: {mode} failed')
    print('d3d8ui-test: every mode passed')


# The pin, g_mix's try and the objects' lock's try, so the test can make
# each of them busy.
AUDIO_WRAPS = ('xi_audio_pin', 'xi_audio_unpin', 'SDL_TryLockMutex',
               'k_event_try_set')


def qemu_icount(exe, base_args, args, cwd):
    """Instructions a run of exe with args takes beyond base_args, by
    xiwl's qemu_icount.py."""
    cmd = [
        sys.executable,
        str(XIWL_DIR / 'tools/qemu_icount.py'), '--per', '200', '--base',
        ' '.join([str(exe)] + base_args),
        str(exe)
    ] + args
    r = subprocess.run(cmd,
                       capture_output=True,
                       text=True,
                       timeout=3600,
                       cwd=cwd,
                       check=False)
    m = re.search(r'instructions\s+([0-9.]+)', r.stdout)
    if not m:
        raise SystemExit('qemu_icount.py said: ' + (r.stdout + r.stderr)[-400:])
    return float(m.group(1))


def audio_test(a):
    """The Wii's audio: the integer mixer against the float one, dsound.c
    through its COM thunks onto sdl_wii.c's output, its ring and threads,
    then the cost of a block of 8 playing buffers."""
    p = Plat(a, 'audio-test')
    out = OUT / f'audio-test-{p.name}'
    out.mkdir(parents=True, exist_ok=True)
    base = runtime_test_flags(p, ['-DXI_AUDIO_DIRECT_TEST'])
    objs = compile_many(runtime_sources(),
                        f'audio-test-{p.name}',
                        cc=(p.cc, base),
                        quiet=True)
    objs += compile_many([f'{TESTS}/wii_audio_test.c'],
                         f'audio-test-{p.name}-main',
                         cc=(p.cc, base + WARN),
                         quiet=True)
    exe = out / 'wii_audio_test'
    run([p.cc] + (p.link or ['-pie']) + ['-o', exe] + objs + [
        '-Wl,' + ','.join('--wrap=' + f
                          for f in AUDIO_WRAPS), '-lm', '-lpthread'
    ])
    for mode in ('1', '0'):
        r = p.go(exe,
                 env=dict(os.environ, FFXI_WII_AUDIO=mode),
                 cwd=out,
                 timeout=1800)
        print(f'FFXI_WII_AUDIO={mode} ({p.name}):')
        show(r, f'audio-test ({p.name}): FFXI_WII_AUDIO={mode}', 4000)
    # The output's threads live, 100 blocks a second with the game stalled.
    r = p.go(exe, ['--live'],
             env=dict(os.environ, FFXI_WII_AUDIO='1'),
             cwd=out,
             timeout=600)
    print(f'--live ({p.name}):')
    show(r, f'audio-test ({p.name}): --live', 2000)
    if p.be:
        n = qemu_icount(exe, ['--bench-run', '50'], ['--bench-run', '250'], out)
        print(f'audio-test (ppc): {n:.0f} instructions a 10 ms block of 8 '
              f'buffers ({n * 100 / 729e6 * 100:.1f}-'
              f'{n * 100 / 729e6 * 200:.1f} % of the Broadway)')
    else:
        r = p.go(exe, ['--bench-run', '3000'], cwd=out, timeout=600)
        print('audio-test (host): ' + r.stdout.strip())
    print(f'audio-test ({p.name}): passed')


# --- xiwl's tests and the port's tests on xiwl's device ---------------------
XIWL_TEST_FLAGS = ['-O3', '-DNDEBUG', '-std=c11', '-ffp-contract=off'
                  ] + XIWL_WARNINGS


def xiwl_manifest(own=False):
    """xiwl's test manifest; own: with the port's tests on its device."""
    m = json.loads((XIWL_DIR / 'tests/manifest.json').read_text())
    if own:
        m['exes'].update(
            json.loads((ROOT / TESTS / 'xiwl_tests.json').read_text())['exes'])
    return m


class XiwlTests:
    """xiwl's libraries built as its tests build them, here or for PowerPC,
    and what links against them."""

    def __init__(self, a, m):
        self.p = Plat(a, 'the xiwl tests', ())
        self.label = 'be' if self.p.be else 'unit'
        if self.p.be:
            self.ar = str(
                Path(self.p.cc).with_name(Path(self.p.cc).name[:-3] + 'ar'))
        else:
            self.ar = shutil.which('ar') or 'ar'
        self.out = OUT / f'xiwl-test-{self.p.name}'
        self.out.mkdir(parents=True, exist_ok=True)
        self.jobs = jobs_of(a)
        self.archives = {}
        for lib, srcs in m['libs'].items():
            ar = self.out / f'lib{lib}.a'
            if ar.exists():
                ar.unlink()
            group = f'xiwl-test-{self.p.name}-{lib}'
            run([self.ar, 'rcs', ar] + self.build(srcs, group))
            self.archives[lib] = ar

    def build(self, srcs, group):
        """srcs: [source, options, options under --be where they differ]."""
        by_flags, obj = collections.defaultdict(list), {}
        for src, *opts in srcs:
            f = XIWL_TEST_FLAGS + [
                x.replace('${XIWL}', str(XIWL_DIR))
                for x in opts[-1 if self.p.be else 0]
            ]
            by_flags[tuple(f)].append('third_party/xiwl/' + src)
        for f, files in by_flags.items():
            obj.update(
                zip(
                    files,
                    compile_many(files,
                                 group,
                                 jobs=self.jobs,
                                 cc=(self.p.cc, f),
                                 quiet=True)))
        return [obj['third_party/xiwl/' + s[0]] for s in srcs]

    def libs(self, names):
        # wl_gfx, a library the upstream links took nothing from, is not in
        # this tree.
        return [str(self.archives[n]) for n in names if n in self.archives]


def xiwl_test(a):
    """xiwl's own tests and the port's on its device. A test that fails
    and is not listed as failing upstream fails this; so does a listed one
    that passes."""
    m = xiwl_manifest(own=True)
    x = XiwlTests(a, m)
    runs = []
    for name, e in m['exes'].items():
        tests = [
            t for t in e['tests'] if x.label in t['labels'] and
            (not a.pattern or a.pattern in t['name'])
        ]
        if not tests:
            continue
        exe = x.out / 'bin' / name
        exe.parent.mkdir(parents=True, exist_ok=True)
        objs = x.build(e['sources'], f'xiwl-test-{x.p.name}-{name}')
        r = subprocess.run([x.p.cc] + XIWL_TEST_FLAGS[:2] + x.p.link +
                           e['link'] + [str(o) for o in objs] +
                           x.libs(e['libs']) +
                           ['-lm', '-o', str(exe)],
                           capture_output=True,
                           text=True,
                           check=False)
        if r.returncode:
            raise SystemExit(f'{name}: link failed\n{r.stderr[-4000:]}')
        runs += [(t, exe) for t in tests]
    n_libs = len(m['libs'])
    print(
        f'xiwl-test ({x.p.name}): {n_libs} libraries, '
        f'{len({e for _, e in runs})} programs, {len(runs)} tests',
        flush=True)

    def one(job):
        t, exe = job
        cwd = x.out / 'run' / t['name']
        cwd.mkdir(parents=True, exist_ok=True)
        try:
            r = x.p.go(exe, t['args'], cwd=cwd, timeout=1800)
            return t['name'], r.returncode == 0, (r.stdout + r.stderr)[-3000:]
        except subprocess.TimeoutExpired:
            return t['name'], False, 'timed out'

    known = m.get('known_failures', {}).get(x.label, {})
    with concurrent.futures.ThreadPoolExecutor(x.jobs) as ex:
        results = sorted(ex.map(one, runs))
    (x.out / 'results.txt').write_text(''.join(
        f'{PASSED[ok]} {n}\n' for n, ok, _ in results))
    bad = []
    for n, ok, text in results:
        if not ok and n not in known:
            bad.append(n)
            print(f'FAIL {n}\n{text}', file=sys.stderr)
        elif not ok:
            print(f'fail {n} (fails upstream too: {known[n]})')
        elif n in known:
            bad.append(n)
            print(
                f'PASS {n}, listed as failing upstream: update '
                'known_failures',
                file=sys.stderr)
    passed = sum(1 for _, ok, _ in results if ok)
    print(f'xiwl-test ({x.p.name}): {passed} of {len(results)} passed; the '
          f'list in {x.out}/results.txt')
    if bad:
        raise SystemExit(f'xiwl-test ({x.p.name}): {len(bad)} unexpected: ' +
                         ' '.join(bad))


def device_test(a,
                name,
                srcs,
                guest_window=True,
                stub=None,
                args=(),
                tail=8000):
    """A test of the port's GX drawing on xiwl's device, its pictures drawn
    on wl/gxsoft. Linked as xiwl's device tests are."""
    m = xiwl_manifest()
    x = XiwlTests(a, m)
    e = m['exes']['test_d3d8_crowdlit']
    f = ['-O2', '-std=gnu11', '-ffp-contract=off', '-fno-strict-aliasing'
        ] + WARN + HOST_TEST + (['-DRT_GUEST_WINDOW'] if guest_window else [])
    f += inc(stub) if stub else []
    f += inc('runtime', 'runtime/portable', 'runtime/portable/winapi',
             'runtime/portable/gfx', 'host', PLAT) + ['-I' + str(XIWL_DIR)]
    objs = compile_many(srcs,
                        f'{name}-{x.p.name}',
                        jobs=x.jobs,
                        cc=(x.p.cc, f),
                        quiet=True)
    exe = x.out / 'bin' / ('wii_' + name.replace('-', '_'))
    exe.parent.mkdir(parents=True, exist_ok=True)
    run([x.p.cc, '-O2'] + x.p.link + e['link'] + objs + x.libs(e['libs']) +
        ['-lm', '-o', exe])
    show(x.p.go(exe, args), f'{name} ({x.p.name})', tail)


def gxchars_test(a):
    """The characters on GX: gxchars_core.c's cache and skin, gxchars.c's
    glue and xiwl's external draw, the pictures the old way, the new and
    the fallback's compared, and the palette skin."""
    device_test(a,
                'gxchars-test', [
                    f'{TESTS}/wii_gxchars_test.c', 'host/gxchars_core.c',
                    'host/gxchars.c'
                ],
                stub=f'{TESTS}/gxchars_stub',
                tail=6000)


def gxzone_test(a):
    """The zone on GX: gxzone_core.c's cache, gxzone.c's glue and xiwl's
    direct draw, each draw's picture the old way and as a display list."""
    device_test(
        a, 'gxzone-test',
        [f'{TESTS}/wii_gxzone_test.c', 'host/gxzone_core.c', 'host/gxzone.c'])


def bench_args(a):
    if getattr(a, 'bench', None):
        return ['bench'] + list(a.bench)
    return ['zgx'] if getattr(a, 'zgx', False) else []


def gxzone3_test(a):
    """The zone's run: wl_d3d8_external_again and gfx_gx_zone.h against
    begin's draw of the same instances, GX's state at every primitive, the
    dry check, the mutations and the cost a draw."""
    device_test(
        a,
        'gxzone3-test',
        [f'{TESTS}/wii_gxzone3_test.c', 'host/gxzone_core.c', 'host/gxzone.c'],
        args=bench_args(a),
        tail=12000)


def gxzone4_test(a):
    """The zone draw as a list call: wl_d3d8_z4_* and gfx_gx_zone4.h
    against begin's draw, the invalidation scenes and the mutations; --zgx
    the zone natively into GX."""
    device_test(a,
                'gxzone4-test', [
                    f'{TESTS}/wii_gxzone4_test.c', 'host/gxzone_core.c',
                    'host/gxzone.c', 'runtime/portable/gfx/gx_native.c'
                ],
                args=bench_args(a),
                tail=12000)


def gxcpkt_test(a):
    """The characters on the packet runtime: a synthetic character drawn by
    actors three ways, the pictures and GX's state compared."""
    device_test(a, 'gxcpkt-test', [f'{TESTS}/wii_gxcpkt_test.c'], tail=12000)


def gxzone4raw_test(a):
    """xiwl's gx_raw.c on synthetic FIFO spans: its list's effect on the
    registers against the span's."""
    device_test(a,
                'gxzone4raw-test', [f'{TESTS}/wii_gxzone4raw_test.c'],
                guest_window=False)


def gxcharslist_test(a):
    """The characters' display lists through gx_raw.c, against the spans
    they come from."""
    device_test(a,
                'gxcharslist-test', [f'{TESTS}/wii_gxcharslist_test.c'],
                guest_window=False)


def gxworld_test(a):
    """The zone instance natively: gxworld.c against a model of the game's
    function written from its instructions, on a simulated device."""
    p = Plat(a, 'gxworld-test', ())
    out = OUT / 'gxworld-test'
    out.mkdir(parents=True, exist_ok=True)
    exe = out / f'gxworld_test_{p.name}'
    run([p.cc] + p.link +
        ['-O2', '-std=gnu11', '-ffp-contract=off', '-fno-strict-aliasing'] +
        WARN + HOST_TEST + ['-DRT_GUEST_WINDOW'] +
        inc(f'{TESTS}/gxworld_stub', 'runtime', 'runtime/portable',
            'runtime/portable/winapi', 'runtime/portable/gfx', 'host', PLAT) + [
                f'{TESTS}/wii_gxworld_test.c', 'host/gxworld.c',
                '-Wl,--wrap=malloc,--wrap=realloc', '-o', exe, '-lm'
            ])
    show(p.go(exe, timeout=1800), f'gxworld-test ({p.name})')


# --- native code against the game's own -------------------------------------
# These copy translated functions out of generated/wii-all into the test's
# build folder, never into the repository: they are your game's code.
GUEST_FN_RE = re.compile(
    r'(?:^|\n)(void (f_[0-9a-f]+(?:_body)?)\(Guest\* g\)\n\{.*?\n\})', re.S)
CALL_RE = re.compile(r'\b(f_[0-9a-f]+(?:_body)?)\(g\)')
STORAGE_RE = re.compile(r'(?:const )?GuestFn (rt_(?:wrap|orig|hook)_(\w+))\b')


@functools.lru_cache(maxsize=1)
def guest_functions():
    gen = ROOT / GEN_ALL
    if not (gen / 'funcs.h').exists():
        raise SystemExit(f'no Wii translation in {GEN_ALL}: run '
                         'tools/build_wii.py host first')
    source = '\n'.join(p.read_text() for p in sorted(gen.glob('funcs_*.c')))
    return {name: text for text, name in GUEST_FN_RE.findall(source)}


def write_unit(test, name, text):
    """build/wii/<test>/<name>, written only when it changes."""
    out = OUT / test
    out.mkdir(parents=True, exist_ok=True)
    unit = out / name
    if not unit.exists() or unit.read_text() != text:
        unit.write_text(text)
    return str(
        unit.relative_to(ROOT)) if unit.is_relative_to(ROOT) else str(unit)


def guest_unit(test, roots, stubs=(), wraps=(), table=None):
    """The translation's roots and every function they call but the stubs,
    which the test stands in for.

    wraps: the wraps whose slots it defines even if nothing copied names
    them. table: None, 'rt' for the runtime's table, or (struct, array) for
    a table of the functions and stubs by address. Returns (path, count).
    """
    functions = guest_functions()
    table_c = (ROOT / GEN_ALL / 'table.c').read_text().splitlines()
    todo, sel, storage = list(roots), {}, []
    while todo:
        while todo:
            name = todo.pop()
            if name in sel or name in stubs:
                continue
            if name not in functions:
                raise SystemExit(f'{test}: {name} is not in {GEN_ALL} (a '
                                 'translation made without its wrap?)')
            sel[name] = functions[name]
            todo += CALL_RE.findall(functions[name])
        # A wrap's slot names the function it starts as: take that too.
        used = '\n'.join(sel.values())
        storage = []
        for line in table_c:
            m = STORAGE_RE.match(line)
            if m and (m.group(2) in wraps or
                      re.search(r'\b' + m.group(1) + r'\b', used)):
                storage.append(re.sub(r'\s*/\*.*?\*/', '', line))
        todo = [
            n for n in re.findall(r'\b(f_[0-9a-f]+(?:_body)?)\b', '\n'.join(
                storage)) if n not in sel
        ]
    plain = sorted(n for n in sel if not n.endswith('_body'))
    text = (f'/* written by tools/build_wii.py {test} from {GEN_ALL}: '
            'never commit it */\n#include "funcs.h"\n')
    if table == 'rt':
        text += '#include "runtime.h"\n' + ''.join(
            f'void {n}(Guest* g);\n' for n in stubs)
    text += '\n'.join(storage) + '\n' + '\n'.join(sel[n] for n in sorted(sel))
    if table == 'rt':
        rows = sorted(plain + list(stubs))
        text += '\nconst RtEntry rt_table[] = {\n'
        text += ''.join(f'    {{ 0x{n[2:]}u, {n} }},\n' for n in rows)
        text += f'}};\nconst unsigned rt_table_count = {len(rows)};\n'
    elif table:
        kind, array = table
        rows = plain + list(stubs)
        text += (f'\nstruct {kind} {{ uint32_t a; GuestFn f; }};\n'
                 f'const struct {kind} {array}[] = {{\n')
        text += ''.join(f'    {{ 0x{n[2:]}u, {n} }},\n' for n in rows)
        count = array.replace('fns', 'fn') + '_count'
        text += f'}};\nconst unsigned {count} = {len(rows)};\n'
    if table != 'rt' and 'rt_mat_mul(' in text:
        text += runtime_mat_mul()
    return write_unit(test, 'guest.c', text + '\n'), len(plain)


def runtime_mat_mul():
    """runtime.c's matrix product, which the Wii's translation calls, for a
    test that does not link the runtime."""
    src = (ROOT / 'runtime/runtime.c').read_text()
    start = src.index('static const uint8_t mat_order')
    end = src.index('\n}\n', src.index('\nvoid rt_mat_mul(')) + 3
    return ('\n#include "runtime.h"\n#if defined(__aarch64__)\n'
            '#include <arm_neon.h>\n#endif\n' + src[start:end])


def translated(test, names, tail=''):
    """The named translated functions alone, and tail."""
    functions = guest_functions()
    missing = [n for n in names if n not in functions]
    if missing:
        raise SystemExit(f'{test}: not in {GEN_ALL}: ' + ', '.join(missing))
    text = (f'/* copied from {GEN_ALL} by tools/build_wii.py {test}: never '
            'commit it */\n#include "funcs.h"\n\n' +
            '\n'.join(functions[n] for n in names) + '\n' + tail)
    return write_unit(test, 'translated.c', text)


def guest_flags(p, extra=(), window=True):
    """The test's own flags: no contraction, as x86's x87 code rounds each
    operation. window: guest memory in a window; else the process's own
    addresses."""
    return [
        '-O2', '-std=gnu11', '-ffp-contract=off', '-fno-strict-aliasing',
        '-D_GNU_SOURCE', '-DXI_WII_TRANSLATION'
    ] + (['-DRT_GUEST_WINDOW'] if window else
         []) + HOST_TEST + list(extra) + inc(GEN_ALL, *TEST_INC) + p.arch


def x86_fma():
    """-mfma where this is an x86 that has it, so fused multiply-adds form
    here as they do on the Broadway."""
    if platform.machine() not in ('x86_64', 'AMD64'):
        return []
    try:
        with open('/proc/cpuinfo', encoding='utf-8') as f:
            has = any(
                line.startswith('flags') and 'fma' in line.split()
                for line in f)
    except OSError:
        has = False
    return ['-mfma'] if has else []


def fused_guest(p, base, what):
    """The compiler and flags for the translation built with contraction,
    as the DOL builds it. Under --be that is devkitPPC where there is one:
    the powerpc-linux-gnu GCC fuses less at the same options."""
    f = [x for x in base if x != '-ffp-contract=off'
        ] + ['-w', '-Os', '-ffp-contract=fast']
    if p.be and tc.PPC and Path(tc.tool('gcc')).exists():
        drop = ('-D_GNU_SOURCE', '-mcpu=750')
        return tc.tool('gcc'), [x for x in f if x not in drop
                               ] + MACHDEP + ['-msdata=none', '-G0']
    if p.be:
        print(f'{what} --be --fused: no devkitPPC, so the translation is '
              'built by the powerpc-linux-gnu GCC, which fuses less')
    return p.cc, f + ([] if p.be else x86_fma())


def count_fused(p, obj, compiler, what):
    """Counts the object's fused multiply-adds. A devkitPPC object loses
    its ABI note so the Linux link takes it."""
    objdump = (str(
        Path(p.cc).with_name(Path(p.cc).name.replace('gcc', 'objdump')))
               if p.be else 'objdump')
    dis = subprocess.run([objdump, '-d', str(obj)],
                         capture_output=True,
                         text=True,
                         check=False).stdout
    n = len(re.findall(r'\s(?:fn?m(?:add|sub)s?|vfn?m(?:add|sub)\w*)\s', dis))
    print(
        f'{what} ({p.name}): the translation built by '
        f'{Path(compiler).name}: {n} fused multiply-adds',
        flush=True)
    if p.be and compiler != p.cc:
        note = obj.with_name(obj.stem + '-linux.o')
        run([
            str(
                Path(p.cc).with_name(Path(p.cc).name.replace('gcc',
                                                             'objcopy'))),
            '--remove-section', '.gnu.attributes', obj, note
        ])
        return note
    return obj


# KzObject::UpdateMotion and what it calls, but four stand-ins that record
# their calls: LookAt, GetGameStatus, a third and the CRT's atexit.
KZPOSE_ROOTS = ('f_1002a140', 'f_1001ab60', 'f_10034330', 'f_1001a420',
                'f_10034620', 'f_100347d0', 'f_1002a9b0')
KZPOSE_STUBS = ('f_1002ac60', 'f_10084390', 'f_10034b80', 'f_10314ac6')


def kzpose_test(a, fast=False):
    """kzpose_core.c against the translation's own UpdateMotion: synthetic
    poses, then the calls the desktop recorded (FFXI_KZPOSE_DUMP), every
    byte and register compared."""
    what = 'kzposefast-test' if fast else 'kzpose-test'
    p = Plat(a, what)
    fused = getattr(a, 'fused', False)
    unit, n = guest_unit('kzpose-test',
                         KZPOSE_ROOTS,
                         KZPOSE_STUBS,
                         table=('kz_fn', 'kz_guest_fns'))
    if p.be:
        p.link = ['-static', '-Wl,-Ttext-segment=0x60000000']
    out = OUT / f'kzpose-test-{p.name}'
    out.mkdir(parents=True, exist_ok=True)
    base = guest_flags(p, window=False)
    gcc, gflags = (fused_guest(p, base, what) if fused else
                   (p.cc, base + ['-w']))
    objs = compile_many([unit],
                        f'kzpose-test-{p.name}-guest' +
                        ('-fused' if fused else ''),
                        jobs=jobs_of(a),
                        cc=(gcc, gflags),
                        quiet=True)
    if fused:
        objs[0] = count_fused(p, objs[0], gcc, what)
    objs += compile_many([
        f'{TESTS}/kzpose_test.c', 'host/kzpose_core.c', 'host/kzpose.c',
        'host/kzpose_trace.c'
    ],
                         f'kzpose-test-{p.name}',
                         jobs=jobs_of(a),
                         cc=(p.cc, base + WARN),
                         quiet=True)
    # Level 2 with the console's float flags, as the DOL builds it. Its
    # bound holds either way.
    fast_flags = [f for f in base if f != '-ffp-contract=off'
                 ] + ['-ffp-contract=fast'] + ([] if p.be else x86_fma())
    objs += compile_many(['host/kzpose_fast.c'],
                         f'kzpose-test-{p.name}-fast',
                         jobs=jobs_of(a),
                         cc=(p.cc, fast_flags + WARN),
                         quiet=True)
    exe = out / ('kzpose_test_fused' if fused else 'kzpose_test')
    run([p.cc, '-O2'] + p.link + objs + ['-lm', '-o', exe])
    records = (Path(a.records) if a.records else ROOT /
               'generated/kzpose_records.bin')
    args = ['--records', records] if records.exists() and not fused else []
    args += ['--fused'] if fused else []
    args += ['--cases', a.cases] if a.cases else []
    if fast:
        bench = a.bench if a.bench is not None else 20
        args += ['--fast'
                ] + (['--bench', bench] if bench and records.exists() else [])
    print(
        f'{what} ({p.name}): {n} of the translation\'s functions; records '
        f'{records if records.exists() else None}',
        flush=True)
    show(p.go(exe, args), f'{what} ({p.name})', 8000)


def kzposefast_test(a):
    """Posing's level 2: kzpose_fast.c on kzpose-test's cases, the floats
    within the bound, and each recorded call timed every way."""
    a.fused = False
    kzpose_test(a, fast=True)


MATHFAST_ROOTS = ('f_10027d10', 'f_10027b80', 'f_10027bd0', 'f_10027c20',
                  'f_10028170')
MATHFAST_WRAPS = ('mat_mul', 'mat_rot_x', 'mat_rot_y', 'mat_rot_z', 'vec_xform')


def mathfast_test(a):
    """The matrix leaves: mathfast.c's wraps against the translation's own
    on random and edge inputs, word for word; the dry path; mutations that
    must be caught."""
    p = Plat(a, 'mathfast-test')
    unit, n = guest_unit('mathfast-test', MATHFAST_ROOTS, wraps=MATHFAST_WRAPS)
    if p.be:
        p.link = ['-static', '-Wl,-Ttext-segment=0x60000000']
    out = OUT / f'mathfast-test-{p.name}'
    out.mkdir(parents=True, exist_ok=True)
    base = guest_flags(p, ['-DMATHFAST_MUTATE'])
    gcc, gflags = (fused_guest(p, base, 'mathfast-test') if a.fused else
                   (p.cc, base + ['-w']))
    objs = compile_many([unit],
                        f'mathfast-test-{p.name}-guest' +
                        ('-fused' if a.fused else ''),
                        jobs=jobs_of(a),
                        cc=(gcc, gflags),
                        quiet=True)
    if a.fused:
        objs[0] = count_fused(p, objs[0], gcc, 'mathfast-test')
    objs += compile_many([f'{TESTS}/mathfast_test.c'],
                         f'mathfast-test-{p.name}',
                         jobs=jobs_of(a),
                         cc=(p.cc, base + WARN),
                         quiet=True)
    # The wraps with the console's float flags. A product of two floats is
    # exact in a double, so fused or not the result is the translation's.
    wrap_flags = [f for f in base if f != '-ffp-contract=off'
                 ] + ['-ffp-contract=fast'] + ([] if p.be else x86_fma())
    objs += compile_many(['host/mathfast.c'],
                         f'mathfast-test-{p.name}-wraps',
                         jobs=jobs_of(a),
                         cc=(p.cc, wrap_flags + WARN),
                         quiet=True)
    exe = out / ('mathfast_test_fused' if a.fused else 'mathfast_test')
    run([p.cc, '-O2'] + p.link + objs + ['-lm', '-o', exe])
    cases = a.cases or (20000 if p.be else 100000)
    print(
        f'mathfast-test ({p.name}): {n} of the translation\'s functions, '
        f'{cases} cases a function',
        flush=True)
    show(p.go(exe, ['--cases', cases]), f'mathfast-test ({p.name})', 8000)
    if a.bench:
        mathfast_bench(p, exe, out)


def mathfast_bench(p, exe, out):
    """The cost of a call, the game's and native: instructions under qemu,
    else time."""
    for fn, name in ((0, 'mat_mul'), (2, 'mat_rot_y'), (4, 'vec_xform')):
        row = []
        for way in ('game', 'native'):
            if p.be:
                row.append(
                    qemu_icount(
                        exe,
                        ['--bench-run', way, str(fn), '50'],
                        ['--bench-run', way, str(fn), '250'], out))
                continue
            t = [
                float(p.go(exe, ['--bench-run', way, fn, k]).stdout.split()[0])
                for k in (100000, 900000)
            ]
            row.append((t[1] - t[0]) / 800000)
        unit = 'instructions' if p.be else 'ns'
        print(f'  bench {name} ({p.name}): the game\'s {row[0]:.1f} {unit} a '
              f'call, native {row[1]:.1f} ({row[1] / row[0] * 100:.0f} %)')


# KzObject::Draw, a part, the device's wrappers and the matrix product the
# test looks up (the translation inlines its calls of it).
KZDRAW_ROOTS = ('f_1002b6e0_body', 'f_1002b6e0', 'f_1002c360', 'f_1002a3b0',
                'f_1000bd50', 'f_1000bdb0', 'f_1000be10', 'f_1000bf30',
                'f_1000be50', 'f_10027d10')
# The stateful guest functions the native code leaves to the game: the
# test stands in for them and records their calls.
KZDRAW_STANDINS = ('f_1002c2d0', 'f_1002c2d0_body', 'f_10039410', 'f_1001d390',
                   'f_1001d240', 'f_1001d350', 'f_1001d3b0', 'f_10026210',
                   'f_10025870', 'f_10009920', 'f_10038a70', 'f_10038a80',
                   'f_10038e10', 'f_10033da0', 'f_1003af10', 'f_1003b210',
                   'f_1003b3c0', 'f_10017100')


def kzdraw_test(a):
    """KzObject::Draw natively: kzdraw.c's wrap against the translation's
    own on a recording device, every call, word and register compared, the
    dry check and mutations that must be caught."""
    p = Plat(a, 'kzdraw-test')
    unit, n = guest_unit('kzdraw-test',
                         KZDRAW_ROOTS,
                         KZDRAW_STANDINS,
                         wraps=('kz_draw', 'mat_mul'))
    out = OUT / f'kzdraw-test-{p.name}'
    out.mkdir(parents=True, exist_ok=True)
    base = guest_flags(p, ['-DKZDRAW_MUTATE'])
    objs = compile_many([unit],
                        f'kzdraw-test-{p.name}-guest',
                        jobs=jobs_of(a),
                        cc=(p.cc, base + ['-w']),
                        quiet=True)
    objs += compile_many([f'{TESTS}/kzdraw_test.c', 'host/kzdraw.c'],
                         f'kzdraw-test-{p.name}',
                         jobs=jobs_of(a),
                         cc=(p.cc, base + WARN),
                         quiet=True)
    exe = out / 'kzdraw_test'
    run([p.cc, '-O2'] + p.link + objs + ['-lm', '-o', exe])
    cases = a.cases or (600 if p.be else 4000)
    print(
        f'kzdraw-test ({p.name}): {n} of the translation\'s functions, '
        f'{cases} cases',
        flush=True)
    show(p.go(exe, ['--cases', cases, '--mut-cases', 150 if p.be else 300]),
         f'kzdraw-test ({p.name})', 8000)


SMALLS_ROOTS = ('f_1021dad0', 'f_100d08b0', 'f_1018a6f0', 'f_1018a880',
                'f_1018a3d0', 'f_1018cec0')
# The guest's steps around KmItem::Proc's tail, the nameplate's glyph work
# and its draw.
SMALLS_STUBS = ('f_1021d770', 'f_1021d990', 'f_1021d7c0', 'f_100fc2d0',
                'f_1021ddd0', 'f_1000cd00', 'f_101219a0', 'f_10121a20')
SMALLS_WRAPS = ('km_proc', 'name2_line', 'name2_draw', 'env_fog', 'env_dist',
                'env_light', 'env_clip', 'ftol')


def smalls_test(a):
    """uifast.c and envfast.c against the translation's own, then their
    dry checks."""
    p = Plat(a, 'smalls-test')
    unit, n = guest_unit('smalls-test', SMALLS_ROOTS, SMALLS_STUBS,
                         SMALLS_WRAPS, ('SmFn', 'sm_fns'))
    out = OUT / f'smalls-test-{p.name}'
    out.mkdir(parents=True, exist_ok=True)
    base = guest_flags(p)
    objs = compile_many([unit],
                        f'smalls-test-{p.name}-guest',
                        cc=(p.cc, base + ['-w']),
                        quiet=True)
    objs += compile_many(
        [f'{TESTS}/wii_smalls_test.c', 'host/uifast.c', 'host/envfast.c'],
        f'smalls-test-{p.name}',
        cc=(p.cc, base + WARN),
        quiet=True)
    exe = out / 'wii_smalls_test'
    run([p.cc] + p.link + ['-o', exe] + objs + ['-lm'])
    print(f'smalls-test ({p.name}): {n} of the translation\'s functions',
          flush=True)
    show(p.go(exe, ['quick'] if p.be else [], timeout=7200),
         f'smalls-test ({p.name})')


CALCLIGHT_ROOTS = ('f_100cb4e0_body', 'f_100cb4e0')
# The frame's dt, the resource lookup, the area's ambient and fog, the
# flash's target.
CALCLIGHT_STUBS = ('f_10014cf0', 'f_10039410', 'f_1018cfb0', 'f_1018cff0',
                   'f_101592c0', 'f_10081600')


def calclight_test(a):
    """CalcLightMatrix natively: calclight.c against the translation's own,
    its dry check and mutations that must be caught."""
    p = Plat(a, 'calclight-test')
    unit, n = guest_unit('calclight-test', CALCLIGHT_ROOTS, CALCLIGHT_STUBS,
                         ('calc_light',), ('ClFn', 'cl_fns'))
    out = OUT / f'calclight-test-{p.name}'
    out.mkdir(parents=True, exist_ok=True)
    base = guest_flags(p, ['-DCALCLIGHT_MUTATE'])
    objs = compile_many([unit],
                        f'calclight-test-{p.name}-guest',
                        cc=(p.cc, base + ['-w']),
                        quiet=True)
    objs += compile_many([f'{TESTS}/calclight_test.c', 'host/calclight.c'],
                         f'calclight-test-{p.name}',
                         cc=(p.cc, base + WARN),
                         quiet=True)
    exe = out / 'calclight_test'
    run([p.cc] + p.link + ['-o', exe] + objs + ['-lm'])
    cases = a.cases or (3000 if p.be else 20000)
    print(
        f'calclight-test ({p.name}): {n} of the translation\'s functions, '
        f'{cases} cases',
        flush=True)
    show(
        p.go(exe, ['--cases', cases, '--mut-cases', 1000 if p.be else 4000],
             timeout=7200), f'calclight-test ({p.name})')


# _ftol's body and the functions the ground shadow's walk reaches that the
# test does not stand in for.
FTOL = 'f_1031326c'
GXSHADOW_TRANSLATED = ('f_101865b0_body', FTOL + '_body', 'f_10168f10',
                       'f_1000bd50', 'f_1000cd00', 'f_1000ca00', 'f_101789d0')


def ftol_test(a):
    """_ftol natively: ftol.c's wrap against the translation's own on edge
    values, random doubles, every control word and x87 top."""
    p = Plat(a, 'ftol-test')
    src = translated('ftol-test', [FTOL + '_body'])
    out = OUT / f'ftol-test-{p.name}'
    out.mkdir(parents=True, exist_ok=True)
    base = guest_flags(p)
    objs = compile_many([f'{TESTS}/wii_ftol_test.c', 'host/ftol.c'],
                        f'ftol-test-{p.name}',
                        cc=(p.cc, base + WARN),
                        quiet=True)
    objs += compile_many([src],
                         f'ftol-test-{p.name}-translated',
                         cc=(p.cc, base + ['-w']),
                         quiet=True)
    exe = out / 'wii_ftol_test'
    run([p.cc] + p.link + ['-o', exe] + objs + ['-lm'])
    show(p.go(exe, ['quick'] if p.be else []), f'ftol-test ({p.name})')


def gxshadow_test(a):
    """The ground shadow walked natively: gxshadow_core.h against the
    game's own walk, every device call, vertex and guest byte compared."""
    p = Plat(a, 'gxshadow-test')
    # The test calls _ftol's translation, not the wrap's slot.
    src = translated('gxshadow-test', GXSHADOW_TRANSLATED,
                     f'void {FTOL}(Guest* g)\n{{\n    {FTOL}_body(g);\n}}\n')
    out = OUT / f'gxshadow-test-{p.name}'
    out.mkdir(parents=True, exist_ok=True)
    # The native code with the console's float flags: it must give the
    # x86's rounding whatever they are. The translation exact (as
    # XI_WII_FP_EXACT=1's DOL) or as the default DOL, contracted, which is
    # expected to differ in the last bits.
    base = [x for x in guest_flags(p) if x != '-ffp-contract=off']
    native = base + ([] if p.be else x86_fma())
    ubsan = a.ubsan and not p.be
    if ubsan:
        native += ['-fsanitize=undefined', '-fno-sanitize-recover=undefined']
    tr = base + (['-ffp-contract=off'] if a.translation == 'exact' else [])
    objs = compile_many(
        [f'{TESTS}/wii_gxshadow_test.c', f'{TESTS}/wii_gxshadow_glue.c'],
        f'gxshadow-test-{p.name}',
        cc=(p.cc, native + WARN),
        quiet=True)
    objs += compile_many([src],
                         f'gxshadow-test-{p.name}-translated-{a.translation}',
                         cc=(p.cc, tr + ['-w']),
                         quiet=True)
    exe = out / 'wii_gxshadow_test'
    # gxshadow.inc's weak reference to the back end's counters, which is
    # not linked here; Apple's linker wants it named.
    weak = ['-Wl,-U,_gfx_gx_shadow_stats'] if sys.platform == 'darwin' else []
    run([p.cc] + p.link + (['-fsanitize=undefined'] if ubsan else []) + weak +
        ['-o', exe] + objs + ['-lm'])
    show(p.go(exe), f'gxshadow-test ({p.name})')


UIPKT_ROOTS = ('f_10120790', 'f_10120760', 'f_1011fe10', 'f_101203f0',
               'f_1011d060', 'f_1011d030', 'f_10026ad0')
# The name lookups and the two-pass helpers of the primitive's wrapper.
UIPKT_STUBS = ('f_103170e8', 'f_10039810', 'f_1003ac80', 'f_1000d660',
               'f_1000cf20', 'f_1000cf90', 'f_10009e20', 'f_1000a290')
UIPKT_WRAPS = ('ui_sprite', 'ui_build', 'ui_build2', 'ui_glyph', 'ui_scaled')


def first_apart(x, y):
    for i, (p, q) in enumerate(zip(x, y)):
        if p != q:
            return f'line {i}: {p} / {q}'
    return f'lengths {len(x)} / {len(y)}'


def ui_runner(p, out, clear, args=()):
    """Runs a UI test with the switches starting with clear unset."""

    def go(exe, env, what):
        e = {k: v for k, v in os.environ.items() if not k.startswith(clear)}
        e.update(env)
        r = p.go(exe, list(args), env=e, cwd=out, timeout=7200)
        if r.returncode:
            print(r.stdout[-4000:] + r.stderr[-3000:], file=sys.stderr)
            raise SystemExit(f'{what}: exit {r.returncode}')
        return r.stdout.splitlines()

    return go


def uipkt_build(p, test, out):
    """uipkt-test's programs: the plain one and a mutation build."""
    unit, n = guest_unit(test, UIPKT_ROOTS, UIPKT_STUBS, UIPKT_WRAPS, 'rt')
    base = runtime_test_flags(p, ['-ffp-contract=off'] + inc(GEN_ALL))
    objs = compile_many(runtime_sources('runtime/portable/winapi/d3d8.c',
                                        'runtime/portable/gfx/gfx_null.c'),
                        f'{test}-{p.name}-rt',
                        cc=(p.cc, base),
                        quiet=True)
    objs += compile_many([unit],
                         f'{test}-{p.name}-guest',
                         cc=(p.cc, base + ['-w', '-DXI_WII_TRANSLATION']),
                         quiet=True)
    wraps = ','.join('--wrap=' + f for f in GFX_RECORD_WRAPS)
    exes = {}
    for tag, extra in (('', []), ('-mut', ['-DUIPKT_MUTATE'])):
        o = compile_many([f'{TESTS}/wii_uipkt_test.c', 'host/uipkt.c'],
                         f'{test}-{p.name}{tag}',
                         cc=(p.cc, base + extra + WARN),
                         quiet=True)
        exes[tag] = out / f'wii_uipkt_test{tag}'
        run([p.cc] + (p.link or ['-pie']) + ['-o', exes[tag]] + objs + o +
            ['-Wl,' + wraps, '-lm', '-lpthread'])
    print(f'{test} ({p.name}): {n} of the translation\'s functions', flush=True)
    return exes


def uipkt_rows(lines):
    rows = [x for x in lines if x.startswith('R ')]
    return rows, next((x for x in lines if x.startswith('T ')), '')


def uipkt_mode(go, exe, ui, batch):
    """One UI mode of uipkt-test; the number of ways that failed."""
    mode = ' '.join(f'{k}={v}' for k, v in ui.items())
    game, _ = uipkt_rows(go(exe, ui, mode + ' game'))
    fails = 0
    for name, env in (('native',
                       dict(FFXI_UI_PKT='1')), ('key', dict(FFXI_UI_PKT='2')),
                      ('dry', dict(FFXI_UI_PKT_DRY='1'))):
        rows, t = uipkt_rows(go(exe, dict(ui, **env), f'{mode} {name}'))
        ok = rows == game and len(rows) > 100
        m = re.search(r'dry compared (\d+) different (\d+)', t)
        k = re.search(r'key fast (\d+) compared (\d+) wrong (\d+)', t)
        if name == 'dry':
            ok = ok and m and int(m.group(1)) > 100 and m.group(2) == '0'
        if name == 'key':
            ok = ok and k and k.group(3) == '0'
        if name == 'native' and batch == '1':
            # The incremental key must have been used.
            ok = ok and k and int(k.group(1)) > 0
        same = 'same' if rows == game else 'APART ' + first_apart(game, rows)
        print(f'{mode} {name}: {same}; {t[2:]}')
        fails += not ok
    return fails


UIPKT_MUTATIONS = (('a blend case swapped', 'UIPKT_MUT',
                    '1'), ('the blend\'s end dropped', 'UIPKT_MUT',
                           '2'), ('a clip compare reversed', 'UIPKT_MUT', '3'),
                   ('a glyph\'s colours not put back', 'UIPKT_MUT',
                    '6'), ('the half rule off', 'UIPKT_D3DMUT',
                           '1'), ('the texture not keyed', 'UIPKT_D3DMUT', '2'))


def uipkt_test(a):
    """The interface's sprites and glyphs as native writers: one script of
    frames through the translation and d3d8.c, the game's way, native, with
    the key checked and with the dry check, in every UI mode; the lines
    must be the same. Then each mutation must be caught."""
    p = Plat(a, 'uipkt-test')
    out = OUT / f'uipkt-test-{p.name}'
    out.mkdir(parents=True, exist_ok=True)
    exes = uipkt_build(p, 'uipkt-test', out)
    go = ui_runner(p, out, ('FFXI_UI', 'UIPKT_'), ['quick'] if p.be else [])
    fails = 0
    for batch in ('0', '1'):
        for direct in ('0', '1', '2'):
            for depth in ('0', '1'):
                ui = dict(FFXI_UI_DIRECT=direct,
                          FFXI_UI_DEPTH=depth,
                          FFXI_UI_BATCH=batch)
                fails += uipkt_mode(go, exes[''], ui, batch)
    ui = dict(FFXI_UI_DIRECT='0', FFXI_UI_DEPTH='1', FFXI_UI_BATCH='1')
    game, _ = uipkt_rows(go(exes['-mut'], ui, 'mutations: the game'))
    for what, key, value in UIPKT_MUTATIONS:
        env = {key: value}
        rows, _ = uipkt_rows(
            go(exes['-mut'], dict(ui, FFXI_UI_PKT='1', **env),
               'mutation ' + what))
        caught = rows != game
        note = 'native ' + APART[caught]
        if key == 'UIPKT_MUT':
            _, t = uipkt_rows(
                go(exes['-mut'], dict(ui, FFXI_UI_PKT_DRY='1', **env),
                   f'mutation {what} (dry)'))
            m = re.search(r'dry compared (\d+) different (\d+)', t)
            caught = caught and bool(m and m.group(2) != '0')
            note += f', dry {m.group(2) if m else None} different'
        print(f'mutation, {what}: {CAUGHT[caught]} ({note})')
        fails += not caught
    if fails:
        raise SystemExit(f'uipkt-test ({p.name}): {fails} failed')
    print(f'uipkt-test ({p.name}): every mode the same, every mutation caught')


NUI_MUTATIONS = ((1, 'a field not settled (SRCBLEND)'),
                 (2, 'a recipe\'s blend factors swapped'),
                 (3, 'a texture never bound again'),
                 (4, 'the vertices\' half-pixel offset dropped'),
                 (5, 'the base not in the key'))
NUI_GX = [
    'runtime/portable/winapi/d3d8.c', 'runtime/portable/gfx/gx_nui.c',
    'runtime/portable/gfx/gfx_gx.c', 'runtime/portable/gfx/gx_native.c',
    f'{TESTS}/wii_nui_stubs.c'
]


def nui_build(a, out):
    """nui-test's programs: d3d8.c, gfx_gx.c and xiwl's device drawing on
    wl/gxsoft, compiled as the Wii's; the plain one and a mutation build."""
    a.be = False
    x = XiwlTests(a, xiwl_manifest())
    p = x.p
    unit, n = guest_unit('nui-test', UIPKT_ROOTS, UIPKT_STUBS, UIPKT_WRAPS,
                         'rt')
    base = runtime_test_flags(p, ['-ffp-contract=off'] + inc(GEN_ALL))
    wii = ['-DFFXI_WII', '-I' + str(XIWL_DIR), '-DWL_HITCLOCK_NONE']
    objs = compile_many(runtime_sources(),
                        'nui-test-host-rt',
                        cc=(p.cc, base),
                        quiet=True)
    objs += compile_many(NUI_GX,
                         'nui-test-host-gx',
                         cc=(p.cc, base + wii),
                         quiet=True)
    objs += compile_many([unit],
                         'nui-test-host-guest',
                         cc=(p.cc, base + ['-w', '-DXI_WII_TRANSLATION']),
                         quiet=True)
    libs = x.libs(('wl_xbox_d3d8', 'wl_gxsoft', 'wl_xbox', 'wl_platform',
                   'wl_codec', 'wl_base'))
    # The mutation build has its own d3d8.c and gx_nui.c.
    redone = NUI_GX[:2]
    exes = {}
    for tag, extra in (('', []), ('-mut', ['-DNUI_MUTATE'])):
        o = compile_many([f'{TESTS}/wii_uipkt_test.c', 'host/uipkt.c'],
                         f'nui-test-host{tag}',
                         cc=(p.cc,
                             base + wii + ['-DNUI_GX_TEST'] + WARN + extra),
                         quiet=True)
        mine = objs
        if tag:
            o += compile_many(redone,
                              'nui-test-host-gx-mut',
                              cc=(p.cc, base + wii + extra),
                              quiet=True)
            gone = tuple(s.replace('/', '_') + '.o' for s in redone)
            mine = [x for x in objs if not x.name.endswith(gone)]
        exes[tag] = out / f'wii_nui_test{tag}'
        run([p.cc, '-pie', '-o', exes[tag]] + mine + o + libs +
            ['-lm', '-lpthread'])
    print(f'nui-test (host): {n} of the translation\'s functions', flush=True)
    return exes


def nui_mode(go, ui, batch, exe):
    """One UI mode of nui-test; the number of ways that failed."""
    mode = ' '.join(f'{k}={v}' for k, v in ui.items())
    game, gprims, _ = go(exe, dict(ui, FFXI_UI_PKT='0'), mode + ' game')
    fails = 0
    for name, env in (('uipkt', dict(FFXI_UI_PKT='1')),
                      ('nui', dict(FFXI_UI_PKT='1', FFXI_GX_NATIVE_UI='1')),
                      ('nui dry', dict(FFXI_UI_PKT='1',
                                       FFXI_GX_NATIVE_UI='2'))):
        rows, prims, n_line = go(exe, dict(ui, **env), f'{mode} {name}')
        ok = rows == game and len(rows) > 100
        # With batches off the old path draws a quad a primitive too, so
        # GX's state must match at each.
        if batch == '0':
            ok = ok and prims == gprims
        if name.startswith('nui'):
            mn = re.search(r'N native (\d+)', n_line)
            ok = ok and mn and int(mn.group(1)) > 100
        if name == 'nui dry':
            md = re.search(r'dry (\d+) different (\d+)', n_line)
            ok = ok and md and int(md.group(1)) > 100 and md.group(2) == '0'
        same = 'same' if rows == game else 'APART ' + first_apart(game, rows)
        if batch == '0':
            same += (', GX the same' if prims == gprims else ', GX APART ' +
                     first_apart(gprims, prims))
        print(f'{mode} {name}: {same}' +
              (f'; {n_line[2:]}' if name.startswith('nui') else ''))
        fails += not ok
    return fails


def nui_test(a):
    """The interface natively into GX: uipkt-test's script on the real
    d3d8.c, gfx_gx.c and xiwl's device, the game's way, today's native
    writers and the GX instance, with the frame clocks on and off; the
    lines, pictures and GX's state must be the same. Then the native way's
    mutations must be caught. This computer only."""
    out = OUT / 'nui-test-host'
    out.mkdir(parents=True, exist_ok=True)
    exes = nui_build(a, out)
    p = Plat(a, 'nui-test')
    run_ = ui_runner(p, out,
                     ('FFXI_UI', 'FFXI_GX', 'UIPKT_', 'NUI_', 'FFXI_PROFILE'),
                     ['quick'] if a.quick else [])

    def go(exe, env, what):
        # The Wii's boot setting of the upwriter lever.
        lines = run_(exe, dict(env, FFXI_GX_UPWRITER='1'), 'nui-test: ' + what)
        rows = [x for x in lines if x.startswith(('R ', 'P '))]
        prims = [x for x in lines if x.startswith('G ')]
        n_line = next((x for x in lines if x.startswith('N ')), '')
        return rows, prims, n_line

    fails = 0
    for clocks in ('0', '1'):
        for batch in ('0', '1'):
            for direct in ('0', '1', '2'):
                for depth in ('0', '1'):
                    ui = dict(FFXI_UI_DIRECT=direct,
                              FFXI_UI_DEPTH=depth,
                              FFXI_UI_BATCH=batch)
                    if clocks == '1':
                        ui['FFXI_PROFILE'] = '1'
                    fails += nui_mode(go, ui, batch, exes[''])
    ui = dict(FFXI_UI_DIRECT='1', FFXI_UI_DEPTH='0', FFXI_UI_BATCH='0')
    game, gprims, _ = go(exes['-mut'], dict(ui, FFXI_UI_PKT='0'),
                         'mutations: the game')
    for k, what in NUI_MUTATIONS:
        rows, prims, _ = go(
            exes['-mut'],
            dict(ui, FFXI_UI_PKT='1', FFXI_GX_NATIVE_UI='1', NUI_MUT=str(k)),
            f'mutation {k}')
        caught = rows != game or prims != gprims
        print(f'mutation, {what}: {CAUGHT[caught]}')
        fails += not caught
    # The console's oracle: the dry check must see the key's hole.
    _, _, n_line = go(
        exes['-mut'],
        dict(ui, FFXI_UI_PKT='1', FFXI_GX_NATIVE_UI='2', NUI_MUT='5'),
        'mutation 5 (dry)')
    md = re.search(r'dry (\d+) different (\d+)', n_line)
    caught = bool(md and md.group(2) != '0')
    print('mutation, the base not in the key, the dry check: '
          f'{CAUGHT[caught]}')
    fails += not caught
    if fails:
        raise SystemExit(f'nui-test (host): {fails} failed')
    print('nui-test (host): every mode the same, every mutation caught')


# --- the square roots --------------------------------------------------------
# newlib's objects in devkitPPC's libm.a that define the wrapped functions.
FASTSQRT_NEWLIB = ('libm_a-wf_sqrt.o', 'libm_a-w_sqrt.o', 'libm_a-ef_sqrt.o',
                   'libm_a-e_sqrt.o')


def fastsqrt_test(a):
    """fastsqrt.h against a correctly rounded sqrt for each model of
    frsqrte, every float in range and random and hard doubles; the wraps on
    every float pattern and the double edge cases. --be: fastsqrt.c as the
    DOL builds it against devkitPPC's own newlib under qemu-ppc, then with
    the worst estimate, where newlib must answer."""
    args = ['--threads', str(min(jobs_of(a), 64))]
    args += (['--quick'] if a.quick else
             []) + (['--doubles', str(a.doubles)] if a.doubles else [])
    if a.be:
        exe, deg, runner = fastsqrt_ppc(a)
        if exe is None:
            return
    else:
        exe, runner, deg = fastsqrt_host(a), [], None
    r = subprocess.run(runner + [str(exe)] + args,
                       timeout=6 * 3600,
                       check=False)
    if r.returncode:
        raise SystemExit('fastsqrt-test: failed')
    if deg:
        r = subprocess.run(runner + [str(deg), '--degraded'] + args,
                           timeout=6 * 3600,
                           check=False)
        if r.returncode:
            raise SystemExit('fastsqrt-test: failed with the worst estimate')


def fastsqrt_host(a):
    out = OUT / 'fastsqrt-test-host'
    out.mkdir(parents=True, exist_ok=True)
    if a.count:
        raise SystemExit('fastsqrt-test --count needs --be: qemu-ppc counts '
                         'the instructions')
    common = [
        '-O2', '-std=gnu11', '-ffp-contract=off', '-fno-math-errno', '-pthread'
    ] + inc(PLAT) + [f'{TESTS}/fastsqrt_test.c', f'{PLAT}/fastsqrt.c', '-lm']
    exe = out / 'fastsqrt_test'
    run([host_cc()] + WARN + x86_fma() + common + ['-o', exe])
    # The self-test must see a fnmsub that rounds twice, the hazard it is
    # there for on the console.
    mut = out / 'fastsqrt_test_fnms2'
    run([host_cc(), '-w', '-DXS_FNMS(a,b,c)=((c)-(a)*(b))'] + common +
        ['-o', mut])
    r = subprocess.run([str(mut), '--selftest-only'] +
                       (['--quick'] if a.quick else []),
                       timeout=3600,
                       check=False)
    if r.returncode != 1:
        raise SystemExit('fastsqrt-test: the self-test did not see a fnmsub '
                         'rounded twice')
    print('fastsqrt-test: the self-test sees a fnmsub rounded twice')
    return exe


def fastsqrt_ppc(a):
    cc, qemu = be_tools('fastsqrt-test --be')
    tc.require()
    out = OUT / 'fastsqrt-test-ppc'
    out.mkdir(parents=True, exist_ok=True)
    dkp = tc.tool('gcc')
    objcopy = str(Path(cc).with_name(Path(cc).name.replace('gcc', 'objcopy')))
    # fastsqrt.c as the DOL compiles it, small data off and the ABI note
    # dropped so the Linux link takes it. -DGEKKO left out: its clock is
    # libogc's.
    dflags = [f for f in MACHDEP if f != '-DGEKKO'] + [
        '-O2', '-g', '-ffunction-sections', '-fdata-sections',
        '-fno-strict-aliasing', '-std=gnu11', '-msdata=none', '-G0',
        '-DXS_TEST_LOG'
    ] + inc(PLAT)
    libm = run([dkp] + MACHDEP + ['-print-file-name=libm.a'],
               capture_output=True,
               text=True).stdout.strip()
    nl = out / 'newlib'
    nl.mkdir(exist_ok=True)
    run([tc.tool('ar'), 'x', libm] + list(FASTSQRT_NEWLIB), cwd=nl)
    for o in FASTSQRT_NEWLIB:
        run([objcopy, '--remove-section', '.gnu.attributes', nl / o])

    def build(tag, defs):
        obj = out / f'fastsqrt_dkp{tag}.o'
        run([dkp] + dflags + defs +
            ['-c', ROOT / PLAT / 'fastsqrt.c', '-o', obj])
        run([objcopy, '--remove-section', '.gnu.attributes', obj])
        exe = out / f'fastsqrt_test{tag}'
        run([cc, '-O2', '-std=gnu11', '-mcpu=750', '-ffp-contract=off'] + WARN +
            ['-pthread'] + inc(PLAT) + ['-static'] + defs +
            [f'{TESTS}/fastsqrt_test.c', obj] +
            [nl / o for o in FASTSQRT_NEWLIB] + FASTSQRT_LINK +
            ['-Wl,--gc-sections', '-o', exe])
        return exe

    exe = build('', [])
    if a.count:
        fastsqrt_count(exe, qemu, a.count, out)
        return None, None, None
    # qemu's frsqrte is exact and refuses nothing, so the fallback runs in
    # a build whose estimate is the architecture's worst.
    deg = build('_worse', ['-DXS_RSQRTE(x)=(xs_frsqrte(x)*(1.0+0x1p-5))'])
    return exe, deg, [qemu]


FASTSQRT_PATHS = ('newlib\'s __ieee754_sqrtf', 'newlib\'s __ieee754_sqrt',
                  'newlib\'s sqrtf', 'newlib\'s sqrt',
                  'the __ieee754_sqrtf wrap', 'the __ieee754_sqrt wrap',
                  'the sqrtf wrap, nothing named',
                  'the sqrt wrap, nothing named', 'the sqrtf wrap on',
                  'the sqrt wrap on', 'the sqrtf wrap off, named',
                  'the sqrt wrap off, named', 'the loop and an empty call')


def fastsqrt_count(exe, qemu, n, out):
    """Instructions a call of each path on n game-like inputs: qemu logs
    every instruction, and the test marks where each path starts and
    ends."""
    nm = str(
        Path(tc.linux_cc()).with_name(
            Path(tc.linux_cc()).name.replace('gcc', 'nm')))
    syms = run([nm, exe], capture_output=True, text=True).stdout
    addr = {
        m.group(2): int(m.group(1), 16) for m in re.finditer(
            r'^([0-9a-f]+) [Tt] (xs_mark_begin|xs_mark_end)$', syms, re.M)
    }
    if len(addr) != 2:
        raise SystemExit('fastsqrt-test --count: no xs_mark_begin or '
                         'xs_mark_end in the test')
    log = out / 'count.log'
    run([
        qemu, '-one-insn-per-tb', '-d', 'exec,nochain', '-D', log, exe,
        '--count', n
    ],
        timeout=3600)
    pc_re = re.compile(rb'^Trace \d+: \S+ \[[0-9a-f]+/([0-9a-f]+)/')
    counts, inside, k = [], False, 0
    with open(log, 'rb') as f:
        for line in f:
            m = pc_re.match(line)
            if not m:
                continue
            pc = int(m.group(1), 16)
            if pc == addr['xs_mark_begin']:
                inside, k = True, 0
            elif pc == addr['xs_mark_end']:
                inside = False
                counts.append(k)
            elif inside:
                k += 1
    log.unlink()
    if len(counts) != len(FASTSQRT_PATHS):
        raise SystemExit(f'fastsqrt-test --count: {len(counts)} paths in the '
                         f'trace, not {len(FASTSQRT_PATHS)}')
    loop = counts[-1] / n
    c = [x / n - loop for x in counts[:-1]]
    print(f'fastsqrt-test --count ({n} inputs; instructions a call, the '
          f'loop\'s {loop:.1f} taken off):')
    for name, v in zip(FASTSQRT_PATHS, c):
        print(f'  {name:42s} {v:8.1f}')
    # newlib's own before the wraps: today's less the __ieee754 wrap it now
    # passes through.
    before = (c[2] - (c[4] - c[0]), c[3] - (c[5] - c[1]))
    worse = []
    for i, f in enumerate(('sqrtf', 'sqrt')):
        print(f'  {f}: newlib {before[i]:.1f}; nothing named {c[6 + i]:.1f}, '
              f'named off {c[10 + i]:.1f}, on {c[8 + i]:.1f}: '
              f'{before[i] / max(c[8 + i], 1):.1f}x fewer')
        if c[6 + i] > before[i] + 2:
            worse.append(f)
    if worse:
        raise SystemExit('fastsqrt-test --count: the default path costs more '
                         'than newlib did (' + ', '.join(worse) + ')')


# --- the recompiler's cuts ---------------------------------------------------
def x87cmp_test(a):
    """The fused x87 compare chains against the unfused translation, by
    tools/wii_cuts_test.py."""
    run([sys.executable, 'tools/wii_cuts_test.py', 'x87cmp'] +
        (['--quick'] if a.quick else []))


def rcut_test(a):
    """The recompiler cuts against the translation without them, by
    tools/wii_cuts_test.py."""
    run([sys.executable, 'tools/wii_cuts_test.py', 'rcut'] +
        (['--quick'] if a.quick else []))


def rcut_check(a):
    """The cut translation against a base made without the cuts, compiled
    for the Broadway as the DOL compiles them."""
    tc.require()
    import wii_rcut_check  # pylint: disable=import-outside-toplevel
    if wii_rcut_check.check(Path(a.base).resolve(), ROOT / GEN_ALL, jobs_of(a)):
        raise SystemExit(1)


# --- the code layout ---------------------------------------------------------
def layout_test(a):
    """wii_layout.py on a small program: the order from a made-up profile,
    the link in it, the two links the same program by its compare, and
    changed code caught. --elf: also two links of the game."""
    sys.path.insert(0, str(ROOT / TESTS))
    import wii_layout_test as lt  # pylint: disable=import-outside-toplevel
    srcs = [f'{TESTS}/wii_layout_test_a.c', f'{TESTS}/wii_layout_test_b.c']
    if a.be:
        cc, qemu = be_tools('layout-test --be')
        out = OUT / 'layout-test-ppc'
        objs = compile_many(srcs,
                            'layout-test-ppc',
                            WARN,
                            cc=(cc, [
                                '-O2', '-std=gnu11', '-ffunction-sections',
                                '-fdata-sections'
                            ]))
        prefix = [cc, '-static']

        def runner(elf):
            return run([qemu, elf], capture_output=True, text=True).stdout
    else:
        tc.require()
        out = OUT / 'layout-test'
        objs = compile_many(srcs, 'layout-test', WARN)
        prefix = [tc.tool('gcc'), '-g'] + MACHDEP + [
            '-Wl,--gc-sections', '-B' + str(tls_scripts()),
            '-L' + str(tc.LIBOGC / 'lib/wii')
        ]
        runner = None

    def link(order, name, relocs=True):
        elf, map_ = out / (name + '.elf'), out / (name + '.map')
        ordered = layout_link(order)[1][:2] if order else []
        run(prefix + ['-Wl,-Map,' + str(map_)] + ordered +
            (['-Wl,--emit-relocs'] if relocs else []) + objs +
            ([] if a.be else ['-logc', '-lm']) + ['-o', elf])
        return elf, map_

    # A static glibc link's IFUNC calls go through stubs the linker adds,
    # so there the compare checks the words that differ and runs both.
    skip = ('.eh_frame', '.eh_frame_hdr', '.note.gnu.build-id') if a.be else ()
    good = lt.check(out, link, runner, skip, relocs=not a.be)
    if a.elf:
        import wii_layout  # pylint: disable=import-outside-toplevel
        print('layout-test: the game\'s two links')
        good = wii_layout.compare(*a.elf) and good
    if not good:
        raise SystemExit(1)


# --- the translation's size on the Broadway ----------------------------------
def generated(gen):
    d = ROOT / gen
    return sorted(
        f'{gen}/{p.name}' for p in d.glob('*.c')) if d.is_dir() else []


def section_sizes(objs):
    """(text, data, bss) summed over objs."""
    text = data = bss = 0
    for i in range(0, len(objs), 64):
        out = subprocess.run([tc.tool('size')] +
                             [str(o) for o in objs[i:i + 64]],
                             capture_output=True,
                             text=True,
                             env=tc.env(),
                             check=True).stdout
        for line in out.splitlines()[1:]:
            parts = line.split()
            if len(parts) >= 3 and parts[0].isdigit():
                text += int(parts[0])
                data += int(parts[1])
                bss += int(parts[2])
    return text, data, bss


def codesize(a):
    """The Wii's translation compiled as the DOL compiles it, and the size
    of its code and data."""
    tc.require()
    opt = '-' + a.opt
    rows, pairs = [], []
    for module, gen in (('all', GEN_ALL), ('ffxi', GEN_FFXI)):
        srcs = generated(gen)
        if not srcs:
            continue
        rd = ['-DXI_RD_ZERO'] if gen == GEN_ALL else []
        objs = compile_many(srcs, f'codesize-{module}-{a.opt}',
                            ['-I' + str(ROOT / gen), '-w'] + rd, jobs_of(a),
                            opt)
        rows.append((module, len(srcs)) + section_sizes(objs))
        pairs += zip(srcs, objs)
    if not rows:
        raise SystemExit('no Wii translation in generated/: run '
                         'tools/build_wii.py host first')
    mb = 2**20
    print(f'\nthe translation for the Broadway ({opt}):')
    total = [0, 0, 0]
    for module, n, text, data, bss in rows:
        print(f'  {module:5s} {n:3d} files: code {text / mb:7.2f} MB, data '
              f'{data / mb:6.2f} MB, bss {bss / mb:6.2f} MB')
        total = [total[0] + text, total[1] + data, total[2] + bss]
    print(f'  total          : code {total[0] / mb:7.2f} MB, data '
          f'{total[1] / mb:6.2f} MB, bss {total[2] / mb:6.2f} MB')
    (OUT / f'codesize-{a.opt}.json').write_text(
        json.dumps({
            'opt': opt,
            'modules': rows,
            'total': total
        }, indent=1))
    if a.by_kind:
        by_kind(pairs, a.opt, jobs_of(a), total[0])


# Every PowerPC instruction is 4 bytes. objdump's line table charges each to
# a line of the generated C, through the call sites of inlined helpers, and
# the generated C says which x86 instruction each line translates.
INSN_RE = re.compile(r'^\s*/\* ([0-9a-f]{8}): (.*) \*/\s*$')
FUNC_RE = re.compile(r'^void f_[0-9a-f]+\(')
LOC_RE = re.compile(r'^(/[^:]*):(\d+)')
INLINED_RE = re.compile(r'^inlined by (/[^:]*):(\d+)')
CODE_RE = re.compile(r'^\s+[0-9a-f]+:\t')
X86_REGS = r'\b(e?[abcd]x|[abcd][lh]|e?[sd]i|e?[sb]p|[sd]il|[sb]pl)\b'
MEM_SIZES = {
    'byte': '8',
    'word': '16',
    'dword': '32',
    'qword': '64',
    'tbyte': '80',
    'xmmword': '128'
}
ENTRY = ('(function entry: registers in)',) * 2


def x86_kind(text):
    """(mnemonic, mnemonic and operand shape) of a generated comment's
    instruction."""
    words = text.split(' ', 1)
    mn, ops = words[0], words[1] if len(words) > 1 else ''
    while mn in ('rep', 'repe', 'repne', 'repz', 'repnz', 'lock') and ops:
        more = ops.split(' ', 1)
        mn, ops = mn + ' ' + more[0], more[1] if len(more) > 1 else ''
    shape = []
    for op in [o.strip() for o in ops.split(',')] if ops else []:
        if '[' in op:
            size = op.split(' ptr', 1)[0] if ' ptr' in op else ''
            shape.append('m' + MEM_SIZES.get(size, ''))
        elif re.fullmatch(r'-?(0x[0-9a-f]+|\d+)', op):
            shape.append('i')
        elif op.startswith('st'):
            shape.append('st')
        elif op.startswith(('xmm', 'mm')):
            shape.append('x')
        else:
            shape.append('r')
    return mn, (mn + ' ' + ','.join(shape)).strip()


def c_pattern(line):
    """A line of generated C with its addresses, constants and registers
    folded."""
    s = line.strip()
    s = re.sub(r'\b0x[0-9A-Fa-f]+(u|ull|ll)?\b', 'N', s)
    s = re.sub(r'\bL_[0-9a-f]+\b', 'L', s)
    s = re.sub(r'\bf_[0-9a-f]+\b', 'F', s)
    return re.sub(X86_REGS, 'R', s)


def line_kinds(path):
    """{line: (mnemonic, shape)} and {line: text} of a generated file, and
    its x86 instructions by mnemonic."""
    kind, text, count = {}, {}, collections.Counter()
    cur = None
    with open(path, encoding='utf-8', errors='replace') as f:
        for n, line in enumerate(f, 1):
            m = INSN_RE.match(line)
            if FUNC_RE.match(line):
                cur = ENTRY
            elif m:
                cur = x86_kind(m.group(2))
                count[cur[0]] += 1
            elif line.startswith('}'):
                cur = None
            if cur:
                kind[n], text[n] = cur, line
    return kind, text, count


def kinds_of(job):
    """Bytes by mnemonic, by shape and by C pattern, x86 instructions by
    mnemonic and bytes no line claims, of one object."""
    src, obj = job
    path = str(ROOT / src)
    kind, text, count = line_kinds(path)
    mn, shape, pat = (collections.Counter() for _ in range(3))
    unclaimed, loc = 0, None
    with subprocess.Popen(
        [tc.tool('objdump'), '-d', '-l', '--inlines',
         str(obj)],
            stdout=subprocess.PIPE,
            text=True,
            env=tc.env(),
            errors='replace') as p:
        for line in p.stdout:
            if CODE_RE.match(line):
                k = kind.get(loc)
                if k:
                    mn[k[0]] += 4
                    shape[k[1]] += 4
                    pat[c_pattern(text[loc])] += 4
                else:
                    unclaimed += 4
                continue
            m = INLINED_RE.match(line)
            if m:
                if m.group(1) == path:
                    loc = int(m.group(2))
                continue
            m = LOC_RE.match(line)
            if m:
                loc = int(m.group(2)) if m.group(1) == path else None
            elif line.startswith('Disassembly of section'):
                loc = None
    return mn, shape, pat, count, unclaimed


def by_kind(pairs, opt, jobs, text_total):
    mn, shape, pat, count = (collections.Counter() for _ in range(4))
    unclaimed = 0
    with concurrent.futures.ProcessPoolExecutor(max_workers=jobs) as ex:
        for a, b, c, d, u in ex.map(kinds_of, pairs):
            mn.update(a)
            shape.update(b)
            pat.update(c)
            count.update(d)
            unclaimed += u
    total = sum(mn.values()) + unclaimed
    mb = 2**20

    def table(title, counter, rows, with_count=False):
        print(f'\n{title} (top {rows} of {len(counter)}):')
        for k, v in counter.most_common(rows):
            extra = (f'  {count[k]:8d} x86 insns, {v / count[k]:5.1f} B each'
                     if with_count and count[k] else '')
            print(f'  {v / mb:7.2f} MB {100 * v / total:5.1f}%  '
                  f'{k[:100]}{extra}')

    # size's figure also counts read-only data: jump tables and constants.
    print(f'\nwhat the code is made of ({opt}): {total / mb:.2f} MB of '
          f'instructions (size says {text_total / mb:.2f} MB), '
          f'{100 * unclaimed / max(total, 1):.1f}% on no line of the '
          'generated C')
    table('by x86 instruction', mn, 40, True)
    table('by x86 instruction and operands', shape, 40)
    table('by line of generated C', pat, 60)
    (OUT / f'codekinds-{opt}.json').write_text(
        json.dumps(
            {
                'opt': '-' + opt,
                'total': total,
                'unclaimed': unclaimed,
                'by_insn': mn.most_common(),
                'insn_count': count.most_common(),
                'by_shape': shape.most_common(),
                'by_c': pat.most_common(2000)
            },
            indent=0))


def codesplit(a):
    """The translation's codesize objects linked as the game could run
    them: the hot list's functions resident, every other one in the paged
    code region at 0x20000000. A link test: the runtime's symbols are left
    unresolved."""
    tc.require()
    hot = set()
    for line in Path(a.hot).read_text().splitlines():
        parts = line.split()
        if len(parts) == 2:
            hot.add((parts[0], parts[1]))
    out = OUT / 'codesplit'
    out.mkdir(parents=True, exist_ok=True)
    objs, renamed, kept = [], 0, 0
    for module in ('all', 'ffxi'):
        for obj in sorted(
            (OUT / 'obj' / f'codesize-{module}-{a.opt}').glob('*.o')):
            syms = run([tc.tool('nm'), '--defined-only', obj],
                       capture_output=True,
                       text=True).stdout
            args = []
            for line in syms.splitlines():
                parts = line.split()
                if len(parts) == 3 and parts[1] in 'tT':
                    if (module, parts[2]) in hot:
                        kept += 1
                    else:
                        args.append(f'--rename-section=.text.{parts[2]}=xicode')
                        renamed += 1
            dst = out / f'{module}_{obj.name}'
            rsp = out / (dst.name + '.args')
            rsp.write_text('\n'.join(args) + '\n')
            run([tc.tool('objcopy'), '@' + str(rsp), obj, dst])
            objs.append(dst)
    if not objs:
        raise SystemExit('no codesize objects: run tools/build_wii.py '
                         f'codesize --opt {a.opt} first')
    # The link test's entry and the runtime's hidden globals, which cannot
    # be left unresolved.
    main_c = write_unit(
        'codesplit', 'main.c', '#include <stdint.h>\n'
        'unsigned char *rt_guest_base;\n'
        'uint32_t rt_reloc_delta;\n'
        'uint32_t rt_lock_contended;\n'
        'int main(void) { return 0; }\n')
    objs += compile_many([main_c], 'codesplit-main')
    full = out / 'codesplit.full.elf'
    rsp = out / 'link.rsp'
    rsp.write_text(''.join(f'"{o}"\n' for o in objs))
    run([tc.tool('gcc'), '-g0'] + MACHDEP + [
        '-Wl,--section-start=xicode=0x20000000',
        '-Wl,--unresolved-symbols=ignore-all', '-Wl,--no-gc-sections',
        '-Wl,-Map,' + str(out / 'codesplit.map'), '@' + str(rsp), '-L' +
        str(tc.LIBOGC / 'lib/wii'), '-logc', '-lm', '-o', full
    ])
    heads = run([tc.tool('readelf'), '-SW', full],
                capture_output=True,
                text=True).stdout
    size_of = {}
    for line in heads.splitlines():
        parts = line.replace('[ ', '[').split()
        if (len(parts) > 6 and parts[0].startswith('[') and
                parts[1] in ('.text', 'xicode')):
            size_of[parts[1]] = int(parts[5], 16)
    dis = run([tc.tool('objdump'), '-d', '--no-show-raw-insn', full],
              capture_output=True,
              text=True).stdout
    code = OUT / 'codesplit_code.bin'
    run([tc.tool('objcopy'), '-O', 'binary', '-j', 'xicode', full, code])
    elf_to_dol(full, OUT / 'codesplit.dol')
    mb = 2**20
    print(f'\nfunctions: {kept} resident (the hot list), {renamed} paged')
    text, paged = size_of.get('.text', 0), size_of.get('xicode', 0)
    print(f'.text (resident, with libogc): {text / mb:.2f} MB; xicode '
          f'(paged): {paged / mb:.2f} MB, {code.stat().st_size / mb:.2f} MB '
          f'in {code.name}')
    stubs = dis.count('bctr') - dis.count('bctrl')
    print('jumps through CTR without a link, the long-branch stubs among '
          f'them: {stubs}')
    dol = OUT / 'codesplit.dol'
    print(f'DOL: {dol.stat().st_size / mb:.2f} MB')


# --- running on the console and in Dolphin -----------------------------------
def rest_of(a):
    return a.rest[1:] if a.rest and a.rest[0] == '--' else a.rest


def dolphin(a):
    """A DOL in Dolphin with build/wii/sd as the card; the plat-test by
    default."""
    dol = Path(a.dol) if a.dol else OUT / 'plat_test.dol'
    elf = dol.with_suffix('.elf')
    # The ELF gives Dolphin symbols, unless the program has a paged code
    # region, which the ELF would load too.
    paged = (dol.parent / (dol.stem + '_code.bin')).exists()
    target = elf if elf.exists() and not paged else dol
    extra = rest_of(a)
    if not extra and dol.name.startswith('plat_test'):
        extra = [
            '--until', 'plat-test: done', '--fail', '^FAIL ', '--seconds', '300'
        ]
    cmd = [
        sys.executable,
        str(ROOT / 'tools/dolphin_run.py'),
        str(target), '--sd',
        str(sd_stage())
    ] + extra
    print('> ' + ' '.join(shlex.quote(c) for c in cmd), flush=True)
    raise SystemExit(subprocess.run(cmd, cwd=ROOT, check=False).returncode)


def net_run(a):
    """A DOL on a Wii over the network; its log and files come back to
    build/wii/netruns."""
    dol = Path(a.dol) if a.dol else OUT / 'plat_test.dol'
    extra = rest_of(a)
    wiiload = os.environ.get('WIILOAD_TOOL') or (tc.dkp_tool('wiiload')
                                                 if tc.TOOLS else '')
    if not Path(wiiload).is_file() and shutil.which('wiiload'):
        wiiload = shutil.which('wiiload')
    cmd = [
        sys.executable,
        str(ROOT / 'tools/wii_net_run.py'), '--wii', a.wii, '--dol',
        str(dol), '--wiiload', wiiload, '--out',
        str(OUT / 'netruns')
    ] + extra
    if a.loader:
        ld = OUT / 'xi-loader.dol'
        if not ld.exists():
            raise SystemExit(f'{ld}: no such file (python3 tools/build_wii.py '
                             'loader)')
        cmd += ['--loader', str(ld)]
    if (not any(e.startswith('--end') for e in extra) and
            dol.name.startswith('plat_test')):
        cmd += ['--end', 'plat-test: done']
    print('> ' + ' '.join(shlex.quote(c) for c in cmd), flush=True)
    raise SystemExit(subprocess.run(cmd, cwd=ROOT, check=False).returncode)


META = """<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<app version="1">
  <name>XI on Anything</name>
  <coder>xi-on-anything</coder>
  <version>{version}</version>
  <short_description>FINAL FANTASY XI, recompiled</short_description>
  <long_description>The Wii port of XI on Anything. Your own game files go \
on the card. boot.dol is the launcher (server, account, updates); the game is \
xi-on-anything.dol.</long_description>
  <arguments>
{args}  </arguments>
  <ahb_access/>
</app>
"""


def copy_changed(src, dst, files):
    """files under src to the same places under dst, those whose size or
    time differ. Returns (copied, bytes)."""
    n = size = 0
    for p in files:
        out = dst / p.relative_to(src)
        st = p.stat()
        try:
            o = out.stat()
            # FAT keeps times to 2 seconds.
            if o.st_size == st.st_size and abs(o.st_mtime - st.st_mtime) < 2:
                continue
        except FileNotFoundError:
            pass
        out.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(p, out)
        os.utime(out, (st.st_atime, st.st_mtime))
        n, size = n + 1, size + st.st_size
    return n, size


def setup_app(a, app):
    """The program, its launcher and its code region into the app folder.
    Returns whether it is the game."""
    dol = Path(a.dol) if a.dol else OUT / 'plat_test.dol'
    if not dol.exists():
        raise SystemExit(f'{dol}: no such file (build it first)')
    # The game goes beside the launcher, which the Homebrew Channel starts.
    game = dol.name.startswith('xi-on-anything') and not a.no_launcher
    if game:
        launcher = Path(a.launcher) if a.launcher else OUT / 'xi-launcher.dol'
        if not launcher.exists():
            raise SystemExit(f'{launcher}: no such file (python3 '
                             'tools/build_wii.py launcher-app)')
        shutil.copyfile(dol, app / 'xi-on-anything.dol')
        shutil.copyfile(launcher, app / 'boot.dol')
        print(f'copied {dol.name} and {launcher.name} (as boot.dol) to {app}')
    else:
        shutil.copyfile(dol, app / 'boot.dol')
        print(f'copied {dol.name} to {app}/boot.dol')
    code = dol.parent / (dol.stem + '_code.bin')
    if code.exists():
        shutil.copyfile(code, app / code.name)
        print(f'copied {code.name} to {app}')
    return game


def setup(a):
    """A DOL onto an SD card, with its meta.xml, run.args, licences and the
    game's settings; with --game and --data the game and the host's data."""
    root = Path(a.sd)
    if not root.is_dir():
        raise SystemExit(f'{root}: not a folder (is the card mounted?)')
    app = root / APP_DIR
    app.mkdir(parents=True, exist_ok=True)
    game = setup_app(a, app)
    args = []
    for extra in a.arg or []:
        args += shlex.split(extra)
    version = json.loads((ROOT / 'runtime.json').read_text())['version']
    (app / 'meta.xml').write_text(
        META.format(version=version,
                    args=''.join(f'    <arg>{x}</arg>\n' for x in args)))
    # A program started with no arguments (Dolphin, or wiiload with none)
    # reads them from run.args.
    (app / 'run.args').write_text(''.join(x + '\n' for x in args))
    print(f'meta.xml and run.args with {len(args)} argument(s)')
    # Licences a copy of the DOL must carry: xiwl's and libdvm's cache's,
    # and the launcher's font.
    notice = ('This program contains code from xiwl, under the MIT License:'
              '\n\n' + (XIWL_DIR / 'LICENSE').read_text() +
              '\n\nand libdvm\'s disc cache, modified, under the Zope Public '
              'License 2.1:\n\n' +
              (XIWL_DIR / 'wl/platform/wii/LICENSE.libdvm').read_text())
    if game:
        notice += ('\n\nThe launcher draws with DejaVu Sans, under its '
                   'licence:\n\n' +
                   (ROOT / PLAT / 'launcher/DejaVu-LICENSE.txt').read_text())
    (app / 'NOTICE.txt').write_text(notice)
    xi = root / 'xi'
    if not a.no_reg:
        xi.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT / PLAT / 'wii.reg', xi / 'wii.reg')
        print(f'copied {PLAT}/wii.reg to {xi}/wii.reg (load it with '
              '--reg-final sd:/xi/wii.reg)')
    if a.game:
        # All of the game, or with --files only those a run read
        # (FFXI_FILE_TRACE's list). Only what is missing or changed.
        src = Path(a.game)
        if a.files:
            listed = (Path(x.strip())
                      for x in Path(a.files).read_text().splitlines()
                      if x.strip())
            files = [p for p in listed if p.is_file() and src in p.parents]
        else:
            files = [p for p in src.rglob('*') if p.is_file()]
        dst = xi / 'FINAL FANTASY XI'
        n, size = copy_changed(src, dst, files)
        print(f'the game: {len(files)} files, {n} copied '
              f'({size / 2**20:.1f} MB) to {dst}')
    if a.data:
        src = Path(a.data)
        n, _ = copy_changed(src, xi / 'data',
                            [p for p in src.rglob('*') if p.is_file()])
        print(f'the host\'s data: {n} files copied to {xi}/data')
    print('read the copy back uncached before you trust it')


# --- the toolchain against its lock ------------------------------------------
def table_row(name, got, state, width=20):
    """A line of toolchain-check's tables."""
    return f'  {name:<{width}} {got:<{width + 2}} {state}'


def check_devkitpro(a, lock, arch, problems, notes):
    import wii_lock  # pylint: disable=import-outside-toplevel
    dk = lock['devkitpro']
    if a.root:
        root, how = Path(a.root).expanduser().resolve(), '--root'
    else:
        root, how = tc.devkitpro(how=True)
    print('\ndevkitPro')
    if not root:
        print('  not found: python3 tools/setup_wii_toolchain.py installs it')
        problems.append('devkitPro not found')
        return
    stamp = root / wii_lock.STAMP
    if stamp.exists():
        release = json.loads(stamp.read_text()).get('release', '?')
        made = f' (installed by setup_wii_toolchain.py: {release})'
    else:
        made = ' (not installed by setup_wii_toolchain.py)'
    print(f'  {root}, found by {how}{made}')
    versions = dk['versions']
    for label, got, want in (('powerpc-eabi-gcc', wii_lock.gcc_version(root),
                              versions['gcc']), ('libogc',
                                                 wii_lock.libogc_version(root),
                                                 versions['libogc'])):
        got = got or 'missing'
        print(
            table_row(label, got,
                      'ok' if got == want else f'DIFFERS: locked {want}'))
        if got != want:
            problems.append(f'{label} {got}, locked {want}')
    if arch not in dk['platforms']:
        print(f'  no file list for {arch} in the lock: only the versions '
              'were compared')
        notes.append(f'devkitPro files not compared ({arch})')
        return
    res = wii_lock.check_tree(root, wii_lock.read_manifest(lock, arch))
    print(table_row('package', 'locked', 'files'))
    for p in dk['packages']:
        check_package(a, p, res.get(p['name'], {
            'files': 0,
            'bad': []
        }), p['versions'].get(arch, '?'), problems, notes)


def check_package(a, p, r, ver, problems, notes):
    name, bad, files = p['name'], r['bad'], r['files']
    if not bad:
        print(table_row(name, ver, f'ok ({files})'))
        return
    counts = collections.Counter(w for _, w in bad)
    summary = ', '.join(f'{n} {w}' for w, n in counts.most_common())
    kind = 'required' if p['required'] else 'optional'
    print(table_row(name, ver, f'{kind}: {summary} of {files}'))
    for path, what in bad[:a.show]:
        print(f'      {path}: {what}')
    if len(bad) > a.show:
        print(f'      ... {len(bad) - a.show} more (--show N)')
    # Of a required package the build uses only some files: only those are
    # required.
    needed = p.get('files_needed')
    if p['required'] and needed:
        used = [f'{x} {w}' for x, w in bad if x in needed]
        if used:
            problems.append(f'{name}: ' + ', '.join(used))
        if len(bad) > len(used):
            notes.append(f'{name}: {len(bad) - len(used)} file(s) the build '
                         'does not use')
    else:
        (problems if p['required'] else notes).append(f'{name}: {summary}')


def check_one(name, got, want, required, problems, notes):
    """A row for an apt package or a Python module; want None is any."""
    tag = 'required' if required else 'optional'
    if got is None:
        (problems if required else notes).append(f'{name} missing')
        state = f'MISSING ({tag})' if required else f'missing ({tag})'
    elif want and got != want:
        notes.append(f'{name} {got}')
        state = f'other version (locked {want})'
    else:
        state = 'ok'
    print(table_row(name, got or '-', state, 26))


def check_packages(lock, problems, notes):
    import wii_lock  # pylint: disable=import-outside-toplevel
    apt = lock['apt']
    ubuntu, snapshot = apt['ubuntu'], apt['snapshot']
    print(f'\napt (Ubuntu {ubuntu}, snapshot {snapshot})')
    if not shutil.which('dpkg-query'):
        print('  no dpkg here: not compared')
    else:
        for p in apt['packages']:
            check_one(p['name'], wii_lock.dpkg_version(p['name']), p['version'],
                      p['required'], problems, notes)
    here, locked = sys.version.split()[0], lock['python']['version']
    print(f'\nPython {here} (locked {locked})')
    if '.'.join(map(str, sys.version_info[:2])) != locked:
        notes.append(f'Python {here}')
    for m in lock['python']['modules']:
        check_one(m['module'],
                  wii_lock.py_module_version(m['module'], m['dist']),
                  m['version'], m['required'], problems, notes)


def toolchain_check(a):
    """What is installed against the lock, line by line. Exits 1 when
    something the build needs is missing or is not the locked file; an
    optional part that differs is only reported."""
    import wii_lock  # pylint: disable=import-outside-toplevel
    lock = wii_lock.load()
    dk, arch = lock['devkitpro'], wii_lock.host_arch()
    problems, notes = [], []
    image = dk['image']
    where_ = ':'.join((image['repository'], image['tag']))
    print(f'{wii_lock.LOCK.relative_to(ROOT)}: ' + dk['release'] +
          f' ({where_}), for {arch}')
    check_devkitpro(a, lock, arch, problems, notes)
    check_packages(lock, problems, notes)
    print('\nHost tools')
    for label, path, required in (
        ('cc (tests)', shutil.which('cc') or shutil.which('gcc'), True),
        ('git', shutil.which('git'), True),
        ('qemu-ppc', tc.qemu(), False),
        ('powerpc-linux-gnu-gcc', tc.linux_cc(), False),
    ):
        state = 'ok' if path else (
            'MISSING' if required else 'missing (optional)')
        print(table_row(label, path or '-', state, 26))
        if not path:
            (problems if required else notes).append(f'{label} missing')
    gd = wii_lock.ghidra_install()
    gv = wii_lock.ghidra_version(gd) if gd else None
    print('\nGhidra (tools/discover.py only; locked ' +
          lock['ghidra']['version'] + ')')
    jython = ''
    if gd:
        found = (gd / 'Ghidra/Extensions/Jython').is_dir()
        jython = ', Jython ' + ('installed' if found else 'MISSING')
    print(f'  {gd or None}: {gv or None}{jython}')
    print()
    for n in notes:
        print('note: ' + n)
    for p in problems:
        print('PROBLEM: ' + p)
    if problems:
        raise SystemExit(f'toolchain-check: {len(problems)} problem(s): '
                         'python3 tools/setup_wii_toolchain.py installs the '
                         'locked devkitPro')
    print('toolchain-check: what the build needs matches the lock' +
          (f' ({len(notes)} note(s))' if notes else ''))


# --- the command line --------------------------------------------------------
def in_docker(argv, amd64=False):
    """Runs this script in devkitPro's image, with the tree mounted.
    Returns its exit code, or None without Docker.

    amd64: the image's x86-64 build, emulated on an Arm computer. A
    PYTHONPATH inside the tree is passed on.
    """
    docker = shutil.which('docker')
    if not docker:
        return None
    print('running in ' + tc.IMAGE + (' (x86-64)' if amd64 else ''), flush=True)
    uid = [] if sys.platform == 'win32' else [
        '-u', f'{os.getuid()}:{os.getgid()}'
    ]
    uid += ['--platform', 'linux/amd64'] if amd64 else []
    out = Path(os.environ.get('XI_WII_BUILD_DIR', OUT)).resolve()
    if not out.is_relative_to(ROOT):
        raise SystemExit('XI_WII_BUILD_DIR must be inside the tree for '
                         'a Docker build')
    env = dict(os.environ,
               XI_WII_BUILD_DIR='/src/' + out.relative_to(ROOT).as_posix())
    paths = [
        Path(x).resolve()
        for x in os.environ.get('PYTHONPATH', '').split(os.pathsep)
        if x
    ]
    inside = [
        '/src/' + x.relative_to(ROOT).as_posix()
        for x in paths
        if x.is_relative_to(ROOT)
    ]
    env['PYTHONPATH'] = ':'.join(inside)
    passed = ['-e', 'PYTHONPATH'] if inside else []
    for k in sorted(env):
        if k.startswith(('XI_WII_', 'FFXI_', 'SOURCE_DATE_EPOCH')):
            passed += ['-e', k]
    # xiwl's file tests write large files to /dev/shm, 64 MB by default.
    cmd = [docker, 'run', '--rm', '--shm-size=1g'] + uid + [
        '-v', f'{ROOT}:/src', '-w', '/src', '-e', 'HOME=/tmp'
    ] + passed + [tc.IMAGE, 'python3', 'tools/build_wii.py'] + argv
    return subprocess.run(cmd, env=env, check=False).returncode


# Tests that build xiwl for this computer.
XIWL_X86 = {
    'xiwl-test', 'gxchars-test', 'gxzone-test', 'gxzone3-test', 'gxzone4-test',
    'gxcpkt-test', 'gxzone4raw-test', 'gxcharslist-test', 'nui-test'
}
# Targets that build with devkitPPC.
DEVKITPPC = {
    'plat-test', 'host', 'launcher-app', 'loader', 'codesize', 'codesplit',
    'rcut-check'
}
# Tests that need Linux: GNU ld's --wrap, which Apple's ld lacks, or guest
# memory mapped low, below the 4 GB macOS keeps empty.
LINUX = {
    'audio-test', 'd3d8ui-test', 'uipkt-test', 'nui-test', 'gxworld-test',
    'gheap-test', 'xiwl-test', 'gxchars-test', 'gxzone-test', 'gxzone3-test',
    'gxzone4-test', 'gxcpkt-test', 'gxzone4raw-test', 'gxcharslist-test',
    'kzpose-test', 'kzposefast-test'
}


def where(a):
    """Re-runs the script in Docker where this computer cannot build the
    target; returns otherwise."""
    dkp = a.target in DEVKITPPC or (a.target == 'layout-test' and not a.be)
    need_dkp = dkp and not tc.DKP
    need_linux = a.target in LINUX and sys.platform == 'darwin'
    # xiwl's tests have x86 and PowerPC asm only; --be builds PowerPC alone.
    amd64 = (a.target in XIWL_X86 and not getattr(a, 'be', False) and
             platform.machine() in ('arm64', 'aarch64'))
    if not need_dkp and not need_linux and not amd64:
        return
    argv = sys.argv[1:]
    if a.target == 'host' and '--no-translate' not in argv:
        argv.append('--no-translate')
    code = in_docker(argv, amd64)
    if code is None:
        if need_dkp:
            tc.require()
        raise SystemExit(f'{a.target} needs Linux: install Docker, or run it '
                         'on Linux')
    sys.exit(code)


def add(sub, name, fn, help_, be=False, jobs=False):
    p = sub.add_parser(name, help=help_, description=help_)
    p.set_defaults(fn=fn)
    if be:
        p.add_argument('--be',
                       action='store_true',
                       help='also for 32-bit big-endian PowerPC Linux, run '
                       'under qemu-ppc')
    if jobs:
        p.add_argument('--jobs', type=int, help='parallel compiles')
    return p


def doc(fn):
    return ' '.join(fn.__doc__.split()) if fn.__doc__ else ''


def programs(sub):
    p = add(sub,
            'host',
            host, 'the game, build/wii/xi-on-anything.dol, and '
            'its launcher',
            jobs=True)
    p.add_argument('--no-translate',
                   action='store_true',
                   help='keep generated/wii-all and wii-ffxi as they are')
    p.add_argument('--layout',
                   help='an order file for .text '
                   '(tools/wii_layout.py), or none; default XI_WII_LAYOUT, '
                   f'else {DEFAULT_LAYOUT}')
    add(
        sub, 'plat-test', plat_test, 'the platform layer\'s self-test, '
        'build/wii/plat_test.dol: one PASS or FAIL line a check')
    add(sub,
        'launcher-app',
        launcher_app, 'the launcher, '
        'build/wii/xi-launcher.dol, the card\'s boot.dol',
        jobs=True)
    add(
        sub, 'loader', loader, 'the resident loader, build/wii/xi-loader.dol: '
        'later network runs go straight to it')
    p = add(sub, 'codesize', codesize, doc(codesize), jobs=True)
    p.add_argument('--opt', default='Os', choices=['Os', 'O2', 'O1'])
    p.add_argument('--by-kind',
                   action='store_true',
                   help='also bytes by x86 '
                   'instruction, operand shape and line of generated C')
    p = add(sub, 'codesplit', codesplit, doc(codesplit))
    p.add_argument('--hot',
                   default=str(OUT / 'hot_functions.txt'),
                   help='the hot list (tools/wii_hotset.py)')
    p.add_argument('--opt', default='Os', choices=['Os', 'O2', 'O1'])
    p = add(sub, 'rcut-check', rcut_check, doc(rcut_check), jobs=True)
    p.add_argument('base', help='a translation made without the cuts')
    p = add(sub, 'be-boot', be_boot, doc(be_boot), jobs=True)
    p.add_argument('--game',
                   help='the FINAL FANTASY XI folder (default '
                   'FFXI_GAME)')
    add(sub,
        'be-host',
        be_host,
        doc(be_host) + ' Run it by '
        'build/wii/be-host/host64_ppc.sh.',
        jobs=True)
    p = add(sub, 'toolchain-check', toolchain_check, doc(toolchain_check))
    p.add_argument('--root', help='the devkitPro root to check')
    p.add_argument('--show',
                   type=int,
                   default=5,
                   help='files listed for each package that differs')


def running(sub):
    p = add(sub, 'dolphin', dolphin, doc(dolphin))
    p.add_argument('dol', nargs='?')
    p.add_argument('rest',
                   nargs=argparse.REMAINDER,
                   help='-- then dolphin_run.py\'s options')
    p = add(sub, 'net-run', net_run, doc(net_run))
    p.add_argument('--wii', required=True, help='the console\'s IP address')
    p.add_argument('--loader',
                   action='store_true',
                   help='through the resident loader')
    p.add_argument('dol', nargs='?')
    p.add_argument('rest',
                   nargs=argparse.REMAINDER,
                   help='-- then wii_net_run.py\'s options')
    p = add(sub, 'setup', setup, doc(setup))
    p.add_argument('--sd', required=True, help='the card\'s root')
    p.add_argument('--dol', help='default build/wii/plat_test.dol')
    p.add_argument('--arg',
                   action='append',
                   help='arguments for meta.xml and run.args, as one string')
    p.add_argument('--game',
                   help='the FINAL FANTASY XI folder, copied to '
                   'sd:/xi/FINAL FANTASY XI')
    p.add_argument('--files',
                   help='with --game: only these files '
                   '(FFXI_FILE_TRACE\'s list)')
    p.add_argument('--data',
                   help='the host\'s data folder, copied to '
                   'sd:/xi/data')
    p.add_argument('--launcher',
                   help='the launcher for boot.dol (default '
                   'build/wii/xi-launcher.dol)')
    p.add_argument('--no-launcher',
                   action='store_true',
                   help='the game as boot.dol, with no launcher')
    p.add_argument('--no-reg',
                   action='store_true',
                   help='leave sd:/xi/wii.reg as it is')


SIMPLE_TESTS = (('slots-test', slots_test), ('reuse-test', reuse_test),
                ('logbehind-test', logbehind_test), ('clean-test', clean_test),
                ('datfree-test', datfree_test), ('ps2eng-test', ps2eng_test),
                ('nettools-test',
                 nettools_test), ('dvm-test', dvm_test), ('be-test', be_test))
BE_TESTS = (('dispobj-test', dispobj_test), ('resfree-test', resfree_test),
            ('ticks-test', ticks_test), ('launcher-test', launcher_test),
            ('net-ring-test', net_ring_test), ('levers-test', levers_test),
            ('pad-test', pad_test), ('gheap-test', gheap_test), ('lookup-test',
                                                                 lookup_test),
            ('d3d8ui-test', d3d8ui_test), ('audio-test', audio_test),
            ('gxworld-test', gxworld_test), ('ftol-test', ftol_test),
            ('uipkt-test', uipkt_test), ('smalls-test', smalls_test))
DEVICE_TESTS = (('gxchars-test', gxchars_test), ('gxzone-test', gxzone_test),
                ('gxcpkt-test', gxcpkt_test),
                ('gxzone4raw-test', gxzone4raw_test), ('gxcharslist-test',
                                                       gxcharslist_test))


def native_tests(sub):
    """The tests of native code against the game's own."""
    kz = add(sub,
             'kzpose-test',
             kzpose_test,
             doc(kzpose_test),
             be=True,
             jobs=True)
    kf = add(sub,
             'kzposefast-test',
             kzposefast_test,
             doc(kzposefast_test),
             be=True,
             jobs=True)
    for p in (kz, kf):
        p.add_argument('--records',
                       help='the calls FFXI_KZPOSE_DUMP '
                       'recorded (default generated/kzpose_records.bin)')
        p.add_argument('--cases',
                       type=int,
                       help='synthetic cases (default 600)')
    kz.add_argument('--fused',
                    action='store_true',
                    help='the translation '
                    'built with contraction, as the DOL\'s: differences '
                    'counted in ulps, not failed')
    kf.add_argument('--bench',
                    type=int,
                    help='runs of each recorded call '
                    'each way, timed (default 20; 0 none)')
    p = add(sub,
            'mathfast-test',
            mathfast_test,
            doc(mathfast_test),
            be=True,
            jobs=True)
    p.add_argument('--fused',
                   action='store_true',
                   help='the translation '
                   'built with contraction, as the DOL\'s')
    p.add_argument('--cases',
                   type=int,
                   help='cases a function (default '
                   '100000; 20000 with --be)')
    p.add_argument('--bench',
                   action='store_true',
                   help='the cost of a call, the game\'s and native')
    p = add(sub,
            'kzdraw-test',
            kzdraw_test,
            doc(kzdraw_test),
            be=True,
            jobs=True)
    p.add_argument('--cases',
                   type=int,
                   help='cases (default 4000; 600 with '
                   '--be)')
    p = add(sub, 'calclight-test', calclight_test, doc(calclight_test), be=True)
    p.add_argument('--cases',
                   type=int,
                   help='cases (default 20000; 3000 '
                   'with --be)')
    p = add(sub, 'nui-test', nui_test, doc(nui_test), jobs=True)
    p.add_argument('--quick', action='store_true')
    p = add(sub, 'gxshadow-test', gxshadow_test, doc(gxshadow_test), be=True)
    p.add_argument('--translation',
                   choices=('exact', 'dol'),
                   default='exact',
                   help='the translation\'s float flags: exact (no '
                   'contraction, the default) or the default DOL\'s')
    p.add_argument('--no-ubsan',
                   dest='ubsan',
                   action='store_false',
                   help='without -fsanitize=undefined on the native code')


def test_targets(sub):
    for name, fn in SIMPLE_TESTS:
        add(sub, name, fn, doc(fn))
    for name, fn in BE_TESTS:
        add(sub, name, fn, doc(fn), be=True)
    for name, fn in DEVICE_TESTS:
        add(sub, name, fn, doc(fn), be=True, jobs=True)
    for name, fn in (('gxzone3-test', gxzone3_test), ('gxzone4-test',
                                                      gxzone4_test)):
        p = add(sub, name, fn, doc(fn), be=True, jobs=True)
        p.add_argument('--bench',
                       nargs=3,
                       metavar=('WAY', 'SCENE', 'DRAWS'),
                       help='only the bench: WAY a (begin) or b (the new '
                       'way), SCENE its number, DRAWS the zone draws')
    sub.choices['gxzone4-test'].add_argument(
        '--zgx',
        action='store_true',
        help='only the zone natively into GX and its mutations')
    p = add(sub, 'update-test', update_test, doc(update_test), be=True)
    p.add_argument('--live',
                   action='store_true',
                   help='only the real swarm: '
                   'the smallest HorizonXI update into a scratch folder, '
                   'checked and deleted (network)')
    p = add(sub, 'xiwl-test', xiwl_test, doc(xiwl_test), be=True, jobs=True)
    p.add_argument('-k',
                   dest='pattern',
                   help='only the tests whose name has this in it')
    p = add(sub, 'layout-test', layout_test, doc(layout_test), be=True)
    p.add_argument('--elf',
                   nargs=4,
                   metavar=('A.elf', 'A.map', 'B.elf', 'B.map'))
    native_tests(sub)
    p = add(sub,
            'fastsqrt-test',
            fastsqrt_test,
            doc(fastsqrt_test),
            be=True,
            jobs=True)
    p.add_argument('--quick', action='store_true', help='a sample')
    p.add_argument('--doubles',
                   type=int,
                   help='doubles in the random and hard set')
    p.add_argument('--count',
                   type=int,
                   help='with --be: instructions a call of each path')
    for name, fn in (('x87cmp-test', x87cmp_test), ('rcut-test', rcut_test)):
        p = add(sub, name, fn, doc(fn))
        p.add_argument('--quick',
                       action='store_true',
                       help='fewer random operands a case')


def main():
    ap = argparse.ArgumentParser(
        description=__doc__.split('\n', 1)[0],
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=__doc__.split('\n', 1)[1])
    sub = ap.add_subparsers(dest='target', required=True, metavar='target')
    programs(sub)
    test_targets(sub)
    running(sub)
    a = ap.parse_args()
    if a.target == 'host' and not a.no_translate:
        translate()
    where(a)
    try:
        a.fn(a)
    except subprocess.CalledProcessError as e:
        raise SystemExit('failed: ' + ' '.join(map(str, e.cmd))[:300]) from None


if __name__ == '__main__':
    main()
