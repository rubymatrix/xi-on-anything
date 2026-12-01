#!/usr/bin/env python3
"""Build XI on Anything's Nintendo Wii port (homebrew, devkitPPC + libogc).

  python3 tools/build_wii.py plat-test
        the platform layer's self-test as build/wii/plat_test.dol. It checks
        the guest window on the MMU, paging to the SD card, files, threads
        and time, one PASS or FAIL line each. Run it in Dolphin or from the
        Homebrew Channel.
  python3 tools/build_wii.py host
        the game as build/wii/xi-on-anything.dol: the translation in
        generated/, the portable runtime, host64 drawing through GX, and the
        Wii's entry, SDL, sockets and TLS. No addons, no Discord.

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
import shlex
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
        '-fno-strict-aliasing', '-DFFXI_WII', '-DXI_WII_TRANSLATION',
        '-DWL_HITCLOCK_NONE'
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


# Sources whose code is mostly cold: -Os, their hot parts -O2 by attribute.
OS_SOURCES = ('runtime/portable/winapi/dsound.c', f'{PLAT}/sdl_wii.c')
# XI_WII_BSS_OLD=1: these tables and queues at their desktop sizes.
BSS_OLD_SOURCES = ('runtime/portable/gwin.c',
                   'runtime/portable/winapi/user32.c')


def per_file(src):
    f = ['-Os'] if src in OS_SOURCES else []
    if os.environ.get('XI_WII_BSS_OLD') == '1' and src in BSS_OLD_SOURCES:
        f.append('-DFFXI_WII_BSS_OLD')
    return f


def memfast_old():
    """XI_WII_MEMFASTOLD=1: newlib's memcpy and friends, not xiwl's."""
    return os.environ.get('XI_WII_MEMFASTOLD') == '1'


def compile_one(job):
    src, obj, extra, own = job
    s = ROOT / src
    obj.parent.mkdir(parents=True, exist_ok=True)
    compiler = tc.tool('gcc')
    if own:
        f = list(own)
    else:
        f = flags() + list(extra) + per_file(src) + (
            [] if s.suffix == '.S' else ['-std=gnu11'])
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


def compile_many(srcs, group, extra=(), cc=None, quiet=False):
    """srcs into objects. cc: the whole flag list, in place of flags()."""
    jobs = [(s, OUT / 'obj' / group / (s.replace('/', '_') + '.o'), extra,
             cc) for s in srcs]
    if not quiet:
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


def link_dol(objs, name, libs, code_region=False, link=()):
    """objs into build/wii/<name>.elf and .dol.

    code_region: the program has a paged code region (section xicode, at
    0x20000000). It goes to <name>_code.bin, which the MMU pages in from the
    card, and the DOL is made without it.
    """
    elf, dol = OUT / (name + '.elf'), OUT / (name + '.dol')
    full = OUT / (name + '.full.elf') if code_region else elf
    rsp = OUT / (name + '.rsp')
    rsp.write_text(''.join(f'"{o}"\n' for o in objs))
    link = ['-Wl,--wrap=' + f for f in WRAPS] + list(link)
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
        # Our converter pads each section to 32 bytes, which elf2dol does
        # not; Dolphin will not boot the game's DOL without that.
        elf_to_dol(elf, dol)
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
    'runtime/portable/memsites.c', f'{PLAT}/tests/wii_plat_test.c',
    f'{PLAT}/tests/wii_pager_test.c'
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


# --- xiwl: the platform library and the Direct3D 8 device on GX -------------
# The members the game links. --gc-sections drops what nothing calls.
XIWL_DIR = ROOT / 'third_party/xiwl'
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


def xiwl_flags(lib, src):
    """xiwl's own options: a release build, -O3 but in wl_base.

    __FILE__ is the path inside the library, wherever the tree is.
    """
    f = ['-I' + str(XIWL_DIR), '-isystem', str(tc.LIBOGC / 'include')]
    f += MACHDEP[1:] + [
        '-ffunction-sections', '-fdata-sections', '-D__wii__', '-DGEKKO',
        '-g', '-O2', '-DNDEBUG', '-std=c11', '-ffp-contract=off',
        '-fno-asynchronous-unwind-tables', '-fno-unwind-tables',
        '-DWL_HITCLOCK_NONE', '-Wall', '-Wextra', '-Wshadow', '-Wconversion',
        '-Wstrict-prototypes', '-Wmissing-prototypes', '-Wvla', '-Wundef',
        '-Werror'
    ]
    f += [] if lib == 'base' else ['-O3']
    # The platform library's memcpy and friends replace newlib's everywhere,
    # through the link's wraps (XIWL_LINK).
    if lib == 'platform' and not memfast_old():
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
] + ['-Wl,--wrap=GX_' + f for f in XIWL_GX_WRAPPED] + [
    '-Wl,-u,dvmDiscCacheCreate'
] + ([] if memfast_old() else [
    '-Wl,--wrap=memcpy,--wrap=memmove,--wrap=memset,--wrap=memcmp',
    '-Wl,-u,__wrap_memcpy'
])
# The game's square roots through fastsqrt.c.
FASTSQRT_LINK = [
    '-Wl,--wrap=sqrtf,--wrap=sqrt,--wrap=__ieee754_sqrtf,--wrap=__ieee754_sqrt'
]
XIWL_LIBS = ['-lwiikeyboard', '-laesnd', '-lasnd']


def xiwl():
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
                zip(group,
                    compile_many(paths, 'xiwl-' + lib, cc=f, quiet=True)))
        objs = [made[src] for src in srcs]
        a = out / f'libxiwl_{lib}.a'
        if a.exists():
            a.unlink()
        run([tc.tool('ar'), 'rcs', a] + objs)
        archives.append(str(a))
    print(f'xiwl: {sum(len(s) for _, s in XIWL)} files', flush=True)
    return ['-Wl,--start-group'] + archives + ['-Wl,--end-group']


# --- the game -------------------------------------------------------------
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
    os.environ.update(
        {k: v for k, v in tc.env().items() if k in ('DEVKITPRO', 'DEVKITPPC')})
    import build_posix  # pylint: disable=import-outside-toplevel
    import thirdparty  # pylint: disable=import-outside-toplevel
    return build_posix, thirdparty


# What host64 needs on the Wii beside the shared sources.
GAME_WII = [
    f'{PLAT}/{f}' for f in ('main_wii.c', 'pads_wii.c', 'sdl_wii.c',
                            'net_wii.c', 'mbedtls_wii.c', 'fastsqrt.c',
                            'tests/wii_pager_test.c')
] + ['runtime/portable/memsites.c', 'runtime/portable/codesets.c']
# The Wii's native versions of hot game functions and its GX drawing of the
# zone and the characters (host/*.inc come in through host64.c).
GAME_HOST = [
    f'host/{f}.c' for f in (
        'calclight', 'envfast', 'ftol', 'gxchars', 'gxchars_core', 'gxworld',
        'gxzone', 'gxzone_core', 'kzdraw', 'kzpose', 'kzpose_core',
        'kzpose_fast', 'kzpose_trace', 'mathfast', 'uifast', 'uipkt')
]
# The GX graphics back end and what it reads the game's frames with.
GAME_GFX = [
    'runtime/portable/gfx/gfx_gx.c', 'runtime/portable/gfx/gx_native.c',
    'runtime/portable/gfx/gx_nui.c', f'{PLAT}/efb_probe.c',
    f'{PLAT}/zone_time.c'
]


# The Wii's own translation, apart from the other ports': XI_TRANSLATE_WII
# makes it small enough for MEM1 (recomp/wii_cuts.py).
GEN_ALL, GEN_FFXI = 'generated/wii-all', 'generated/wii-ffxi'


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
        '--image', bp.GEN_FFXI_IMAGE, '--retail', build.FFXI_RETAIL,
        '--module', 'ffxi', '--out', GEN_FFXI, '--all'
    ])


def host(args):
    """build/wii/xi-on-anything.dol, from the Wii's translation."""
    del args
    tc.require()
    OUT.mkdir(parents=True, exist_ok=True)
    bp, thirdparty = desktop_tools()
    gen_all = bp.generated(GEN_ALL.split('/')[1])
    gen_ffxi = bp.generated(GEN_FFXI.split('/')[1])
    if not gen_all or not gen_ffxi or not (ROOT / 'generated/build.h').exists():
        raise SystemExit('no Wii translation in generated/: run '
                         'tools/build_wii.py host without --no-translate')
    thirdparty.build('mbedtls')
    tls = thirdparty.flags('mbedtls') + MBEDTLS_CONFIG
    inc = ['-I' + str(ROOT / d) for d in (
        'runtime/portable/winapi', 'runtime/portable/gfx', 'host',
        'third_party/sdl3/include')]
    wl = ['-I' + str(XIWL_DIR), '-ffile-prefix-map=' + str(XIWL_DIR) + '/=']
    skip = set(bp.GFX_SOURCES) | {'host/discord.c'}
    gfx = sorted(set(GAME_GFX) | {
        p.relative_to(ROOT).as_posix()
        for p in (ROOT / 'runtime/portable/gfx').glob('gfx_gx_*.c')
    })
    gfx = [s for s in gfx if (ROOT / s).exists()]
    hosts = [s for s in bp.HOST_SOURCES if s not in skip
             ] + gfx + GAME_HOST + ['host/addons_none.c']
    # Ours first: their errors show in seconds, the translation's take a while.
    objs = compile_many(bp.PORTABLE + hosts, 'host',
                        inc + tls + wl + ['-Dmain=xi_host_main'])
    entry = [s for s in WII if not s.endswith('dvm_cache_fix.c')]
    objs += compile_many(entry + GAME_WII, 'entry',
                         inc + tls + wl + ['-DXI_WII_XIWL'])
    # RD is 0 in FFXiMain's translation only: FFXi.dll's has its own base.
    for gen, part, rd in ((GEN_ALL, gen_all, ['-DXI_RD_ZERO']),
                          (GEN_FFXI, gen_ffxi, [])):
        objs += compile_many(part, gen.replace('generated/', 'gen-'),
                             ['-I' + str(ROOT / gen), '-w', '-Os'] + rd)
    return link_dol(objs, 'xi-on-anything',
                    [thirdparty.archive('mbedtls')] + xiwl() + XIWL_LIBS +
                    LIBS,
                    link=XIWL_LINK + FASTSQRT_LINK)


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
    h = sub.add_parser('host')
    h.add_argument('--no-translate', action='store_true',
                   help='keep generated/wii-all and wii-ffxi as they are')
    a = ap.parse_args()
    if a.target == 'host' and not a.no_translate:
        translate()
    if not tc.DKP and tc.docker():
        argv = sys.argv[1:]
        if a.target == 'host' and '--no-translate' not in argv:
            argv.append('--no-translate')
        sys.exit(in_docker(argv))
    {'plat-test': plat_test, 'host': host}[a.target](a)


if __name__ == '__main__':
    main()
