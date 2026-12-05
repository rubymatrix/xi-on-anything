"""Build driver for Windows (MSVC).

  python tools/build.py difftest   translate the CRT slice, build and run tests/runtime/difftest.c (x86)
  python tools/build.py host       translate everything, build the stand-in FFXiMain.dll and
                                   tests/boot.exe, and run the boot test (x86, R2)
  python tools/build.py boot64     the same translation built for a 64-bit host with the portable
                                   runtime (runtime/portable), and tests/boot64.exe run (x64, R3.1)
  python tools/build.py host64     the 64-bit game host (x64): FFXiMain and FFXi.dll translated, the
                                   portable runtime, SDL3 and the Direct3D 12 back end
  python tools/build.py host64-headless
                                   the same host with no graphics (gfx_null.c), for measuring the
                                   game's CPU time alone: build/host64-headless.exe
  python tools/build.py host64-gl  host64 on the OpenGL 4.3 back end (the Switch's), for testing it here:
                                   build/host64-gl.exe
  python tools/build.py gfxtest-gl tests/gfx/gfx_test.c on the OpenGL back end (no scene effects)
  python tools/build.py uwp-lib    host64 as a library for the UWP app (platforms/xbox/): build/uwp/ffxi_uwp.lib
  python tools/build.py gfxtest    the Direct3D 12 back end and the D3D8 front end, offscreen, without
                                   the game (tests/gfx/gfx_test.c, tests/gfx/d3d8_test.c); needs no prepare

Needs generated/FFXiMain.unpacked.dll and generated/build.json from
python tools/prepare.py, which picks the retail build. Its addresses go to
generated/build.h.

Builds are incremental. The recompiler rewrites funcs.h and funcs_NNN.c only
when their text changes. An object is recompiled when its source or an
included header is newer (compile_stale).
"""
import json
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import buildinfo  # noqa: E402

# The retail build tools/prepare.py chose (recomp/meta/builds.json); None before it has run.
BUILD = buildinfo.current(required=False)
META = BUILD and BUILD['ffximain_meta']  # per-build metadata (from the discovery pass)
IMAGE = os.path.join(ROOT, 'generated', 'FFXiMain.unpacked.dll')
RETAIL = os.path.join(ROOT, 'generated', 'FFXiMain.retail.dll')  # verified copy, written by prepare.py
BUILD_H = os.path.join(ROOT, 'generated', 'build.h')
SLICE = BUILD and ','.join(BUILD['crt'].values())  # the CRT functions tests/runtime/difftest.c compares
CFLAGS = ['/nologo', '/O2', '/MT', '/W3', '/std:c11', '/bigobj', '/I', 'runtime', '/I', 'runtime\\win32', '/I',
          'generated']
# 64-bit hosts: guest memory is a window (guest.h) and the runtime is
# runtime/portable. gfx_fx.c needs C11 atomics.
CFLAGS64 = ['/nologo', '/O2', '/MT', '/W3', '/std:c11',
            '/experimental:c11atomics', '/bigobj', '/DRT_GUEST_WINDOW',
            '/I', 'runtime', '/I', 'runtime\\portable', '/I', 'generated']

# Struct offsets the runtime reads, as 2026 builds have them; a build's
# "offsets" in recomp/meta/builds.json overrides them.
OFFSETS = {
    'chars_table': 0x13820,
    'km_table': 0x9868,
    'km_table1': 0x9894,
    'km_sizes': 0x19891,
    'km_serial': 0x198c8,
}

# Wii-originated addresses, hooks and wraps. Desktop loads the portable
# fast-path subset; XI_TRANSLATE_WII=1 loads all of them.
WII_META = os.path.join(ROOT, 'recomp', 'meta', 'wii.json')
PORTABLE_WII_WRAPS = frozenset({
    'calc_light', 'env_clip', 'env_dist', 'env_fog', 'env_light', 'ftol',
    'km_proc', 'kz_draw', 'kz_pose', 'mat_mul', 'mat_rot_x', 'mat_rot_y',
    'mat_rot_z', 'name2_line', 'pose', 'shadow_ground', 'ui_build', 'ui_build2',
    'ui_glyph', 'ui_scaled', 'ui_sprite', 'vec_xform',
})
PORTABLE_WII_HOOKS = frozenset({'name2_draw'})
PORTABLE_WII_ADDR_PREFIXES = (
    'calclight_', 'env_', 'km_', 'kz_', 'kzdraw_', 'name2_',
    'shadow_ground_', 'uipkt_',
)
PORTABLE_WII_ADDRS = frozenset({
    'chars_b_double', 'chars_b_env_xf', 'chars_b_half', 'chars_b_prims',
    'chars_b_project', 'chars_b_reflect_xf', 'pose_camera', 'ui_rect',
})


def section(name):
    """Returns BUILD[name] merged with recomp/meta/wii.json entries.

    XI_TRANSLATE_WII=1 gets every Wii entry. Desktop builds get only the
    portable native fast-path subset.
    """
    items = BUILD.get(name, {})
    with open(WII_META, encoding='utf-8') as f:
        wii = json.load(f)['builds'].get(BUILD['build'], {}).get(name, {})
    if not wii:
        return items
    if os.environ.get('XI_TRANSLATE_WII', '0') == '1':
        return dict(items, **wii)
    if name == 'wraps':
        extra = {k: v for k, v in wii.items() if k in PORTABLE_WII_WRAPS}
    elif name == 'hooks':
        extra = {k: v for k, v in wii.items() if k in PORTABLE_WII_HOOKS}
    elif name == 'addresses':
        extra = {
            k: v
            for k, v in wii.items()
            if k in PORTABLE_WII_ADDRS
            or k.startswith(PORTABLE_WII_ADDR_PREFIXES)
        }
    else:
        extra = {}
    return dict(items, **extra)


def wii_cut_defines():
    """The Wii translation's cuts that change its results, as build.h
    defines. host/levers.inc reports them, and the Wii's tests run a
    24-bit x87 control word at 53 bits under FFXI_FRCW, as that
    translation never rounds to single precision. Empty for other ports."""
    if os.environ.get('XI_TRANSLATE_WII', '0') != '1':
        return []
    sys.path.insert(0, os.path.join(ROOT, 'recomp'))
    import wii_cuts  # pylint: disable=import-outside-toplevel
    cuts = (('X87CMP', wii_cuts.X87CMP, 'x87 compare chains fused'),
            ('FRCW', wii_cuts.FRCW, 'no x87 result rounded by the precision '
             'control: a 24-bit control word stops it (RT_FCW_GUARD)'),
            ('RDATA', wii_cuts.RDATA, 'x87 operands in read-only data as '
             'literals'),
            ('FTOLSUM', wii_cuts.FTOL, 'a call of _ftol moves only what it '
             'reads and changes'))
    return [f'#define FFXI_{name} 1 /* {why} */'
            for name, on, why in cuts if on]


def write_build_h():
    """generated/build.h: the addresses of this build that the runtime and tests name directly."""
    lines = ['/* Generated by tools/build.py from recomp/meta/builds.json. Do not edit. */', '#pragma once',
             '#define FFXI_BUILD "%s"' % BUILD['build'],
             '#define FFXI_VERSION "%s" /* the version string patch.ver carries */' % BUILD['version']]
    if BUILD.get('ffximain_sha'):
        lines.append('#define FFXI_SHA256 "%s" /* the FFXiMain.dll this client is recompiled from */' % BUILD['ffximain_sha'])
    for k, v in section('addresses').items():
        lines.append('#define FFXI_%s 0x%08xu' % (k.upper(), int(v, 16)))
    for k, v in dict(OFFSETS, **{k: int(v, 16) for k, v in BUILD.get('offsets', {}).items()}).items():
        lines.append('#define FFXI_OFFSET_%s 0x%xu' % (k.upper(), v))
    for k, v in section('hooks').items():
        lines.append('#define FFXI_HOOK_%s 0x%08xu /* rt_hook_%s runs here */' % (k.upper(), int(v, 16), k))
    for k, v in section('wraps').items():
        lines.append('#define FFXI_WRAP_%s 0x%08xu /* rt_wrap_%s may replace this function */' % (k.upper(), int(v, 16), k))
    # host/frame.c: the frame delta's callers that truncate it (tools/version/frame_sites.py)
    sites = BUILD.get('frame_int_sites', [])
    if sites:
        lines.append('#define FFXI_FRAME_INT_SITE_COUNT %d' % len(sites))
        lines.append('#define FFXI_FRAME_INT_SITES ' + ', '.join('0x%08xu' % int(v, 16) for v in sites))
    once = BUILD.get('frame_cam_once', []) + BUILD.get('frame_look_once', [])
    if len(once) == 4:
        lines.append('#define FFXI_FRAME_CAM_ONCE ' + ', '.join('0x%08xu' % int(v, 16) for v in once))
    once = BUILD.get('frame_once_sites', [])
    if once:
        lines.append(f'#define FFXI_FRAME_ONCE_SITE_COUNT {len(once)}')
        lines.append('#define FFXI_FRAME_ONCE_SITES ' +
                     ', '.join(f'0x{int(v, 16):08x}u' for v in once))
    waits = BUILD.get('frame_wait_sites', [])
    if waits:
        lines.append('#define FFXI_FRAME_WAIT_SITE_COUNT %d' % len(waits))
        lines.append('#define FFXI_FRAME_WAIT_SITES ' + ', '.join('0x%08xu' % int(v, 16) for v in waits))
    if BUILD.get('frame_net_clock'):
        lines.append('#define FFXI_FRAME_NET_CLOCK 0x%08xu' % int(BUILD['frame_net_clock'], 16))
    geometry = BUILD.get('geometry', {})
    lines.append('#define FFXI_GEOMETRY_LAYOUT %d' % geometry.get('layout', 0))
    for k in ('info', 'callback', 'palette', 'counts'):
        lines.append('#define FFXI_GEOMETRY_%s 0x%08xu' % (k.upper(), int(geometry.get(k, '0'), 16)))
    for k, v in BUILD['crt'].items():
        a = int(v, 16)
        lines.append('#define CRT_%s 0x%08xu' % (k.upper(), a))
        lines.append('#define F_%s f_%08x' % (k.upper(), a))
    # host/modern.c's addresses: FFXI_MODERN is 1 only when this build has every one of them (a
    # build carried without them, or with one unmapped, gets 0 and every address 0: not called).
    modern = BUILD['modern']
    whole = bool(BUILD['modern_keys']) and all(modern.get(k, '').startswith('0x') for k in BUILD['modern_keys'])
    lines.append('#define FFXI_MODERN %d /* Config > Modern and Config > Menus */' % whole)
    for k in BUILD['modern_keys']:
        lines.append('#define FFXI_MODERN_%s 0x%08xu' % (k.upper(), int(modern[k], 16) if whole else 0))
    # recomp/meta/features.json resolved for this build (buildinfo.features): FFXI_FEATURE_<ID> 1 or 0, and
    # the whole table for host64 --features and its log
    feats = BUILD['features']
    for f in feats:
        lines.append('#define FFXI_FEATURE_%s %d%s' % (f['id'].upper(), f['on'], ' /* %s */' % f['why'] if f['why'] else ''))
    lines.append('#define FFXI_FEATURE_COUNT %d' % len(feats))
    lines.append('#define FFXI_FEATURE_TABLE ' + ', '.join(
        '{ %s, %s, %d, %s }' % (json.dumps(f['id']), json.dumps(f['title']), f['on'], json.dumps(f['why'])) for f in feats))
    lines += wii_cut_defines()
    text = '\n'.join(lines) + '\n'
    try:
        with open(BUILD_H) as f:
            if f.read() == text:
                return
    except OSError:
        pass
    with open(BUILD_H, 'w') as f:
        f.write(text)


PORTABLE = ['runtime\\runtime.c', 'runtime\\portable\\plat_win.c', 'runtime\\portable\\gwin.c', 'runtime\\portable\\watermark.c',
            'runtime\\portable\\gthread.c', 'runtime\\portable\\winapi\\thunk.c', 'runtime\\portable\\winapi\\pe.c',
            'runtime\\portable\\winapi\\k32.c', 'runtime\\portable\\gamecore\\gamecore.c', 'runtime\\portable\\vfs.c',
            'runtime\\portable\\winapi\\kobj.c', 'runtime\\portable\\winapi\\k32_io.c', 'runtime\\portable\\gamecore\\gamecore_slots.c',
            'runtime\\portable\\winapi\\reg.c', 'runtime\\portable\\winapi\\ole.c', 'runtime\\portable\\gamecore\\gamecore_files.c',
            'runtime\\portable\\winapi\\k32_misc.c', 'runtime\\portable\\gamecore\\gamecore_presence.c',
            'runtime\\portable\\geometry\\geometry_simd.c', 'runtime\\portable\\geometry\\geometry_guest.c']


def msvc_env(arch='x86'):
    pf = os.environ.get('ProgramFiles(x86)', r'C:\Program Files (x86)')
    vswhere = os.path.join(pf, 'Microsoft Visual Studio', 'Installer', 'vswhere.exe')
    vs = subprocess.check_output([vswhere, '-latest', '-products', '*', '-property', 'installationPath'], text=True).strip()
    vcvars = os.path.join(vs, 'VC', 'Auxiliary', 'Build', 'vcvarsall.bat')
    env = dict(os.environ)
    env['PATH'] = os.path.dirname(vswhere) + ';' + env['PATH']
    out = subprocess.check_output('"%s" %s >nul && set' % (vcvars, arch), shell=True, text=True, env=env)
    for line in out.splitlines():
        if '=' in line:
            k, v = line.split('=', 1)
            env[k] = v
    return env


def run(cmd, env=None):
    print('>', ' '.join(cmd) if len(' '.join(cmd)) < 200 else ' '.join(cmd)[:200] + ' ...')
    if env is not None:
        # CreateProcess searches the parent's PATH, not env's: resolve cl/link against the VS PATH.
        exe = shutil.which(cmd[0], path=env['PATH'])
        if exe:
            cmd = [exe] + cmd[1:]
    if not os.path.isabs(cmd[0]) and os.path.exists(os.path.join(ROOT, cmd[0])):
        cmd = [os.path.join(ROOT, cmd[0])] + cmd[1:]  # relative programs are ours, under ROOT
    subprocess.check_call(cmd, cwd=ROOT, env=env)


def compile_stale(env, sources, objdir, extra, cflags=CFLAGS):
    """Compiles every out-of-date source and returns the objects.

    An object is out of date when it is missing, older than its source or
    any header cl read for it, or has no header list. cl
    /sourceDependencies writes that list beside the object as
    <source name>.json.
    """
    os.makedirs(os.path.join(ROOT, objdir), exist_ok=True)
    times = {}  # (the headers sources share, read once)

    def newer(path, than):
        if path not in times:
            times[path] = os.path.getmtime(path) if os.path.exists(path) else float('inf')  # (gone: rebuild)
        return times[path] > than

    def out_of_date(s):
        name = os.path.basename(s)
        obj = os.path.join(ROOT, objdir, os.path.splitext(name)[0] + '.obj')
        deps = os.path.join(ROOT, objdir, name + '.json')
        if not os.path.exists(obj) or not os.path.exists(deps):
            return True
        built = os.path.getmtime(obj)
        with open(deps) as f:
            headers = json.load(f)['Data']['Includes']
        return newer(os.path.join(ROOT, s), built) or any(newer(h, built) for h in headers)

    stale = [s for s in sources if out_of_date(s)]
    if stale:
        print('compiling %d of %d' % (len(stale), len(sources)))
        run(['cl', '/c', '/MP'] + cflags + extra + ['/sourceDependencies', objdir + '\\'] + stale + ['/Fo:%s\\' % objdir],
            env)
    return [os.path.join(objdir, os.path.splitext(os.path.basename(s))[0] + '.obj') for s in sources]


def depfile_paths(text):
    """Returns the files a GCC or clang depfile (-MMD) lists for an object.

    Paths are the host's. On Windows that means D:\\work\\... with a drive
    colon and backslashes. Splitting at the first colon or using shlex mangles
    them, so every dependency looks missing and every object stale. Escapes
    follow make: a space or '#' after a backslash (earlier backslashes
    doubled), and '$' as "$$". Any other backslash belongs to the path, and
    one at the end of a line continues it.
    """
    body = text.split('.o:', 1)[-1]  # after the target (it is the .o; a drive's colon comes before)
    body = re.sub(r'\\\r?\n', ' ', body)
    unescape = lambda m: m.group(1)[:len(m.group(1)) // 2] + m.group(2) if m.group(2) else '$'
    return [re.sub(r'(\\+)([ #])|\$\$', unescape, t) for t in re.findall(r'(?:\\+[ #]|\S)+', body)]


def gcc_out_of_date(root, obj, deps):
    """compile_stale's rule for GCC and clang.

    Used by build_posix.py, build_mingw.py and build_switch.py, whose
    compiles write deps with -MMD -MF. obj is out of date when it or deps is
    missing (an older build's object), or when any file deps lists (the
    source and every header it read) is newer or gone. Relative paths are
    relative to root.
    """
    if not os.path.exists(obj) or not os.path.exists(deps):
        return True
    built = os.path.getmtime(obj)
    with open(deps, encoding='utf-8', errors='replace') as f:
        paths = depfile_paths(f.read())
    for p in paths:
        p = p if os.path.isabs(p) else os.path.join(root, p)
        if not os.path.exists(p) or os.path.getmtime(p) > built:
            return True
    return False


def recomp(out, extra):
    # host hook points (recomp.py --hooks), host-replaceable functions (--wraps)
    hooks = ','.join(f'{k}={v}' for k, v in section('hooks').items())
    wraps = ','.join(f'{k}={v}' for k, v in section('wraps').items())
    # addons' code patches, translated as variants (--patches): generated/patches.json
    patches = os.path.join(ROOT, 'generated', 'patches.json')
    text = json.dumps(BUILD['patches'], indent=1, sort_keys=True)
    if not os.path.exists(patches) or open(patches).read() != text:
        with open(patches, 'w') as f:
            f.write(text)
    run([sys.executable, 'recomp/recomp.py', '--meta', META, '--image', IMAGE, '--retail', RETAIL, '--out', out]
        + (['--hooks', hooks] if hooks else []) + (['--wraps', wraps] if wraps else [])
        + (['--patches', patches] if BUILD['patches'] else []) + extra)


def difftest(env):
    recomp('generated/slice', ['--functions', SLICE])
    gen = ['generated\\slice\\' + f for f in sorted(os.listdir(os.path.join(ROOT, 'generated', 'slice'))) if f.endswith('.c')]
    objs = compile_stale(env, gen + ['runtime\\runtime.c', 'tests\\runtime\\difftest.c'], 'build\\slice', ['/I', 'generated\\slice'])
    run(['link', '/nologo', '/OUT:build\\difftest.exe', '/MACHINE:X86', '/DYNAMICBASE:NO', '/BASE:0x00400000'] + objs, env)
    run(['build\\difftest.exe'], env)


def host(env):
    recomp('generated/all', ['--all'])
    gen = ['generated\\all\\' + f for f in sorted(os.listdir(os.path.join(ROOT, 'generated', 'all'))) if f.endswith('.c')]
    objs = compile_stale(env, gen + ['runtime\\runtime.c', 'runtime\\win32\\bridge.c', 'runtime\\win32\\loader.c',
                                     'platforms\\windows\\ffximain.c'], 'build\\all', ['/I', 'generated\\all'])
    os.makedirs(os.path.join(ROOT, 'build', 'host'), exist_ok=True)
    # Fixed base, out of the way of the game image's preferred 0x10000000 (it may still be relocated).
    run(['link', '/nologo', '/DLL', '/DEF:platforms\\windows\\ffximain.def', '/OUT:build\\host\\FFXiMain.dll', '/MACHINE:X86',
         '/BASE:0x60000000', '/DYNAMICBASE:NO', 'ole32.lib', 'user32.lib', 'synchronization.lib'] + objs, env)
    boot = compile_stale(env, ['tests\\runtime\\boot.c'], 'build\\boot', [])
    run(['link', '/nologo', '/OUT:build\\boot.exe', '/MACHINE:X86', 'ole32.lib', 'uuid.lib'] + boot, env)
    run(['build\\boot.exe', 'build\\host\\FFXiMain.dll', RETAIL], env)
    run(['build\\boot.exe', 'build\\host\\FFXiMain.dll', RETAIL, 'relocate'], env)  # as inside the retail launcher


def boot64(env):
    recomp('generated/all', ['--all'])
    gen = ['generated\\all\\' + f for f in sorted(os.listdir(os.path.join(ROOT, 'generated', 'all'))) if f.endswith('.c')]
    objs = compile_stale(env, gen + PORTABLE + ['tests\\runtime\\boot64.c'], 'build\\all64', ['/I', 'generated\\all'], CFLAGS64)
    run(['link', '/nologo', '/OUT:build\\boot64.exe', '/MACHINE:X64', 'synchronization.lib'] + objs, env)
    # the game's registry keys, as a Mac player would bring them (build/ is gitignored)
    reg = os.path.join(ROOT, 'build', 'ffxi.reg')
    subprocess.call(['reg', 'export', r'HKLM\SOFTWARE\WOW6432Node\PlayOnlineUS', reg, '/y'], stdout=subprocess.DEVNULL)
    run(['build\\boot64.exe', RETAIL, BUILD['game']] + ([reg] if os.path.exists(reg) else []), env)


FFXI_META = BUILD and BUILD['ffxi_meta']
FFXI_IMAGE = os.path.join(ROOT, 'generated', 'FFXi.unpacked.dll')  # written by tools/prepare.py
FFXI_RETAIL = os.path.join(ROOT, 'generated', 'FFXi.retail.dll')
SDL3 = os.environ.get('SDL3_DIR', r'C:\Dev\SDL3\SDL3-3.4.16')  # the SDL3 VC development package, unpacked
# the graphics back end on Windows: Direct3D 12, its shaders generated as
# HLSL and compiled at run time, and the scene settings (gfx_fx.c)
GFX_SOURCES = ['runtime\\portable\\gfx\\gfx_fx.c',
               'runtime\\portable\\gfx\\gfx_hlsl.c',
               'runtime\\portable\\gfx\\gfx_hlsl_shaders.c',
               'runtime\\portable\\gfx\\gfx_d3d12.c']
# Direct3D 11 (gfx_d3d11.c) beside Direct3D 12 in one host, for adapters
# Direct3D 12 cannot use. --gfx picks one, and gfx_select.c falls back to the
# other when the first fails.
MULTI_SOURCES = ['runtime\\portable\\gfx\\gfx_d3d11.c',
                 'runtime\\portable\\gfx\\gfx_select.c']
MULTI_CFLAGS = ['/DGFX_MULTI']
# gfx_rt.hlsl's entry points and their targets. Ray tracing (inline ray
# queries, the heap read directly) needs shader model 6.6 and the Windows
# SDK's dxc at build time. The other shaders are built at run time
# (D3DCompile).
RT_SHADERS = [('rt_vs', 'vs_6_6'), ('rt_clay', 'ps_6_6'), ('rt_gi', 'ps_6_6'), ('rt_ao', 'ps_6_6'), ('rt_giblur', 'ps_6_6'),
              ('rt_nclear', 'cs_6_6'), ('rt_nsum', 'cs_6_6'), ('rt_nresolve', 'cs_6_6')]


def rt_shaders(env):
    """Writes generated/gfx_rt_dxil.h: gfx_rt.hlsl's entry points as DXIL.

    Each is a byte array (RT_<entry>). The header holds GFX_RT_NONE instead
    when dxc is missing or fails, and the game then traces no rays. A
    changed header makes gfx_d3d12.c's objects stale.
    """
    src = os.path.join(ROOT, 'runtime', 'portable', 'gfx', 'gfx_rt.hlsl')
    out = os.path.join(ROOT, 'generated', 'gfx_rt_dxil.h')
    dxc = shutil.which('dxc', path=env['PATH'])
    head = '/* generated by tools/build.py rt_shaders from runtime/portable/gfx/gfx_rt.hlsl */\n#pragma once\n'
    text = head
    try:
        if not dxc:
            raise RuntimeError("dxc not found (the Windows SDK's)")
        tmp = os.path.join(ROOT, 'build', 'rt')
        os.makedirs(tmp, exist_ok=True)
        for entry, target in RT_SHADERS:
            obj = os.path.join(tmp, entry + '.dxil')
            subprocess.run([dxc, '-nologo', '-T', target, '-E', entry, '-O3', '-Qstrip_debug', '-Fo', obj, src], cwd=ROOT,
                           env=env, check=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            data = open(obj, 'rb').read()
            rows = [', '.join('0x%02x' % b for b in data[i:i + 24]) for i in range(0, len(data), 24)]
            text += 'static const unsigned char RT_%s[] = {\n    %s\n};\n' % (entry, ',\n    '.join(rows))
    except (RuntimeError, subprocess.CalledProcessError) as e:
        print('ray tracing shaders not built (%s): the game traces no rays' % (getattr(e, 'output', None) or e))
        text = head + '#define GFX_RT_NONE 1\n'
    if not os.path.exists(out) or open(out).read() != text:
        with open(out, 'w') as f:
            f.write(text)
        for d, _, files in os.walk(os.path.join(ROOT, 'build')):
            for name in ('gfx_d3d12.obj', 'gfx_d3d12.o'):  # build.py's, build_mingw.py's
                if name in files:
                    os.remove(os.path.join(d, name))
GFX_LIBS = ['d3d12.lib', 'd3d11.lib', 'dxgi.lib', 'd3dcompiler.lib',
            'dxguid.lib']
# the OpenGL 4.3 back end (the Switch's, docs/platforms/switch-dev.md), built here to be tested without one: SDL3's GL
# context, its functions loaded through SDL (no GL library to link)
GL_SOURCES = ['runtime\\portable\\gfx\\gfx_gl.c', 'runtime\\portable\\gfx\\gfx_msl.c', 'runtime\\portable\\gfx\\gfx_msl_shaders.c',
              'runtime\\portable\\gfx\\gfx_fx.c']
GL_CFLAGS = ['/DGFX_GL']
HOST_BASE = ['runtime\\portable\\winapi\\user32.c', 'runtime\\portable\\winapi\\d3d8.c', 'runtime\\portable\\winapi\\dsound.c',
             'runtime\\portable\\winapi\\input.c', 'runtime\\portable\\winapi\\dinput.c', 'runtime\\portable\\winapi\\ws2.c', 'host\\host64.c',
             'host\\signin\\lsb_login.c', 'host\\ui\\datui.c', 'host\\ui\\uidraw.c', 'host\\modern.c', 'host\\padmap.c', 'host\\cexi.c', 'host\\discord.c', 'host\\frame.c', 'host\\scene.c', 'host\\ps2fix.c', 'host\\texload.c', 'host\\texcache.c', 'host\\signin\\signin.c', 'host\\sewave.c', 'host\\ui\\ui_art.c', 'host\\ui\\vicons.c',
             'host\\signin\\keychain.c', 'host\\appdefaults.c', 'runtime\\portable\\sampler_win.c',
             'runtime\\portable\\geometry\\geometry_hooks.c',
             'host\\frametrace.c', 'host\\pace.c',
             'host\\kzpose.c', 'host\\kzpose_core.c', 'host\\kzpose_fast.c',
             'host\\kzpose_trace.c', 'host\\calclight.c', 'host\\envfast.c',
             'host\\mathfast.c', 'host\\ftol.c', 'host\\uifast.c',
             'host\\uipkt.c', 'host\\kzdraw.c']
HOST_SOURCES = HOST_BASE + GFX_SOURCES
# the sign-in screen's: stb_image
HOST_INCLUDES = ['/I', 'third_party\\stb']
# the sign-in screen itself (host/signin/signin.c), the Modern panel (host/modern.c) and what only they use
SIGNIN_SCREEN = ['host\\signin\\signin.c', 'host\\sewave.c', 'host\\modern.c', 'host\\padmap.c', 'host\\ui\\datui.c', 'host\\ui\\uidraw.c', 'host\\ui\\ui_art.c']
# the LandSandBoat sign-in's TLS is SChannel here (secur32.lib); mbedtls on POSIX hosts
HOST_LIBS = ['synchronization.lib', 'ws2_32.lib', 'advapi32.lib', 'bcrypt.lib', 'secur32.lib'] + GFX_LIBS


# The addon host (host/addons/, docs/addons.md): its C and C++ sources, the
# embedded Lua (tools/embed_lua.py), and the vendored libraries it links:
# LuaJIT (built by its own msvcbuild.bat in a copy of its tree), Dear ImGui,
# LuaSocket (Winsock back end) and LuaFileSystem.
ADDON_DIR = os.path.join(ROOT, 'host', 'addons')
IMGUI = ['third_party\\imgui\\' + f for f in ('imgui.cpp', 'imgui_draw.cpp', 'imgui_tables.cpp', 'imgui_widgets.cpp',
                                                'imgui_demo.cpp')] + ['third_party\\imgui\\misc\\cpp\\imgui_stdlib.cpp']
LUASOCKET = ['third_party\\luasocket\\src\\' + f for f in ('luasocket.c', 'timeout.c', 'buffer.c', 'io.c', 'auxiliar.c',
                                                              'compat.c', 'options.c', 'inet.c', 'except.c', 'select.c', 'tcp.c',
                                                              'udp.c', 'wsocket.c', 'mime.c')]
ADDON_INCLUDES = ['/I', 'host\\addons', '/I', 'third_party\\luajit\\src', '/I', 'third_party\\imgui', '/I',
                  'third_party\\luasocket\\src', '/I', 'third_party\\lfs', '/DIMGUI_USER_CONFIG="imconfig_xi.h"',
                  '/D_CRT_SECURE_NO_WARNINGS', '/DLUASOCKET_NODEBUG']


def luajit(env, uwp):
    """Builds LuaJIT as a static library.

    Includes our parser patch and Lua 5.2 compatibility. Built by its own
    msvcbuild.bat in a copy of third_party/luajit. The UWP app's copy has
    the dynamic CRT and no JIT, because a packaged app without the
    codeGeneration capability may not make executable memory.
    """
    work = os.path.join(ROOT, 'build', 'third_party', 'luajit-uwp' if uwp else 'luajit-win')
    lib = os.path.join(work, 'src', 'lua51.lib')
    src_tree = os.path.join(ROOT, 'third_party', 'luajit')
    newest = max(os.path.getmtime(os.path.join(d, f)) for d, _, fs in os.walk(src_tree) for f in fs)
    if os.path.exists(lib) and os.path.getmtime(lib) >= newest:
        return lib
    if os.path.exists(work):
        shutil.rmtree(work)
    shutil.copytree(src_tree, work)
    bat = os.path.join(work, 'src', 'msvcbuild.bat')
    text = open(bat).read()
    extra = ' /MD /DLUAJIT_DISABLE_JIT' if uwp else ' /MT'
    text = text.replace('@set LJCOMPILE=cl /nologo /c /O2 /W3', '@set LJCOMPILE=cl /nologo /c /O2 /W3' + extra, 1)
    if uwp:  # the interpreter's DynASM source must be generated without the JIT too (buildvm_arch.h)
        text = text.replace(' -D JIT ', ' ')
    open(bat, 'w').write(text)
    print('> msvcbuild.bat lua52compat static (%s)' % ('uwp' if uwp else 'win'))
    # msvcbuild.bat runs itself and the tools it builds (minilua, buildvm) from the current folder,
    # which cmd refuses when NoDefaultCurrentDirectoryInExePath is set
    env = {k: v for k, v in env.items() if k.lower() != 'nodefaultcurrentdirectoryinexepath'}
    subprocess.check_call(['cmd', '/c', 'msvcbuild.bat', 'lua52compat', 'static'], cwd=os.path.join(work, 'src'), env=env)
    return lib


def addon_objects(env, cflags, objdir, uwp=False):
    """The addon host's objects and LuaJIT's library, compiled with the host's C flags (C++: the same
    runtime, C++17)."""
    run([sys.executable, 'tools/embed_lua.py'])
    names = sorted(os.listdir(ADDON_DIR))
    c = ['host\\addons\\' + f for f in names if f.endswith('.c')] + ['generated\\addons_lua.c']
    cpp = ['host\\addons\\' + f for f in names if f.endswith('.cpp')]
    sdl_inc = ['/I', os.path.join(SDL3, 'include')]
    cxx = [f for f in cflags if f != '/std:c11'] + ['/std:c++17', '/EHsc', '/Zc:__cplusplus']
    objs = compile_stale(env, c, objdir + '\\addons', ADDON_INCLUDES + sdl_inc + HOST_INCLUDES + ['/I', 'runtime\\portable'], cflags)
    objs += compile_stale(env, cpp, objdir + '\\addons_cpp', ADDON_INCLUDES + sdl_inc + HOST_INCLUDES + ['/I', 'runtime\\portable'], cxx)
    objs += compile_stale(env, IMGUI, objdir + '\\imgui', ADDON_INCLUDES, cxx)
    objs += compile_stale(env, LUASOCKET, objdir + '\\luasocket', ADDON_INCLUDES, cflags)
    # without LuaSocket's src/ on the path: its io.h would stand in for the CRT's, which lfs needs here
    lfs_inc = ['/I', 'third_party\\luajit\\src', '/D_CRT_SECURE_NO_WARNINGS']
    objs += compile_stale(env, ['third_party\\lfs\\lfs.c'], objdir + '\\lfs', lfs_inc, cflags)
    # SQLite and its Lua binding (Windower's sqlite3 module)
    objs += compile_stale(env, ['third_party\\sqlite\\sqlite3.c', 'third_party\\sqlite\\lsqlite3\\lsqlite3.c'], objdir + '\\sqlite',
                          ADDON_INCLUDES + ['/I', 'third_party\\sqlite', '/DSQLITE_THREADSAFE=0', '/DSQLITE_OMIT_LOAD_EXTENSION'], cflags)
    return objs + [luajit(env, uwp)]


def sdl3():
    """SDL3's include flags and import library."""
    if not os.path.exists(os.path.join(SDL3, 'include', 'SDL3', 'SDL.h')):
        raise SystemExit('SDL3 not found at %s: unpack SDL3-devel-<version>-VC.zip there, or set SDL3_DIR' % SDL3)
    return ['/I', os.path.join(SDL3, 'include')], os.path.join(SDL3, 'lib', 'x64', 'SDL3.lib')


def translate():
    """FFXiMain and FFXi.dll translated to C (only the files whose text changed are rewritten)."""
    recomp('generated/all', ['--all'])
    run([sys.executable, 'recomp/recomp.py', '--meta', FFXI_META, '--image', FFXI_IMAGE, '--retail',
         FFXI_RETAIL, '--module', 'ffxi', '--out', 'generated/ffxi', '--all'])


def game_objects(env):
    """FFXiMain and FFXi.dll translated and compiled: the objects every 64-bit host links."""
    translate()
    gen = ['generated\\all\\' + f for f in sorted(os.listdir(os.path.join(ROOT, 'generated', 'all'))) if f.endswith('.c')]
    gen_ffxi = ['generated\\ffxi\\' + f for f in sorted(os.listdir(os.path.join(ROOT, 'generated', 'ffxi'))) if f.endswith('.c')]
    objs = compile_stale(env, gen, 'build\\all64', ['/I', 'generated\\all'], CFLAGS64)
    objs += compile_stale(env, gen_ffxi, 'build\\ffxi64', ['/I', 'generated\\ffxi'], CFLAGS64)
    return objs


def host_resources(env, objdir):
    """platforms/windows/host64.rc (the game's icon, the file's description and its manifest) as a .res for link."""
    res = os.path.join(objdir, 'host64.res')
    os.makedirs(os.path.join(ROOT, objdir), exist_ok=True)
    run(['rc', '/nologo', '/fo', res, 'platforms\\windows\\host64.rc'], env)
    return res


# AMD's FSR SDK DLLs for upscale 2 (gfx_d3d12.c fsr_sdk_load): FSR 4 on a
# Radeon RX 6000 or later, FSR 3.1 elsewhere. Too large for the repository
# (the upscaler is 57 MB), so they come from the SDK's tag, are checked
# against the tag's git blob hashes, and are kept in generated/fsr_sdk/. MIT
# license (third_party/fsr_sdk).
FSR_SDK_TAG = 'v2.4.0'
FSR_SDK_DLLS = {
    'amd_fidelityfx_loader_dx12.dll': 'f1afee09dd3bcded005c722b1e94befb3ee3f9e6',
    'amd_fidelityfx_upscaler_dx12.dll': '6d01d9f52c412fc336350f04e948eb1bee196a38',
}


def fsr_dlls(out):
    """The FSR SDK's DLLs beside host64.exe in out; without them (offline, say) the game upscales with FSR 1."""
    import hashlib
    import urllib.request
    cache = os.path.join(ROOT, 'generated', 'fsr_sdk')
    os.makedirs(cache, exist_ok=True)
    for name, blob in FSR_SDK_DLLS.items():
        path = os.path.join(cache, name)

        def good():
            if not os.path.isfile(path):
                return False
            with open(path, 'rb') as f:
                data = f.read()
            return hashlib.sha1(b'blob %d\0' % len(data) + data).hexdigest() == blob

        if not good():
            url = ('https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/%s/Kits/FidelityFX/signedbin/%s'
                   % (FSR_SDK_TAG, name))
            try:
                urllib.request.urlretrieve(url, path)
            except OSError as e:
                print('warning: %s not fetched (%s): upscale 2 will be FSR 1' % (name, e))
                return
            if not good():
                os.remove(path)
                print('warning: %s is not the FSR SDK %s one: upscale 2 will be FSR 1' % (name, FSR_SDK_TAG))
                return
        shutil.copy(path, os.path.join(ROOT, out))


def host64(env):
    """The 64-bit game host: FFXiMain and FFXi.dll translated, the portable runtime, SDL3."""
    objs = game_objects(env)
    sdl_inc, sdl_lib = sdl3()
    rt_shaders(env)
    objs += compile_stale(env, PORTABLE + HOST_SOURCES + MULTI_SOURCES,
                          'build\\host64', sdl_inc + HOST_INCLUDES,
                          CFLAGS64 + MULTI_CFLAGS)
    objs += addon_objects(env, CFLAGS64, 'build\\host64')
    # Addons' ffi.C looks in the exe's own exports first, then the CRT,
    # kernel32, user32 and gdi32. The D3DX and gdifonts stand-ins
    # (host/addons/d3d_ffi.c, gdifont_ffi.c) are __declspec(dllexport), so
    # host64.exe exports them. link also writes an unused import .lib/.exp.
    # Win32 functions are the real ones (win32_ffi.c is empty on Windows).
    # Functions in other DLLs (winmm's PlaySound, shell32) need xi.lua to
    # ffi.load the real DLL instead of mapping them to ffi.C.
    objs.append(host_resources(env, 'build\\host64'))
    # /MAP: tools/debug/sample_report.py reads FFXI_SAMPLE's samples against it
    run(['link', '/nologo', '/OUT:build\\host64.exe', '/MANIFEST:NO', '/MAP:build\\host64.map', '/MACHINE:X64', sdl_lib] + HOST_LIBS + objs, env)
    shutil.copy(os.path.join(SDL3, 'lib', 'x64', 'SDL3.dll'), os.path.join(ROOT, 'build'))
    fsr_dlls('build')
    buildinfo.stamp(os.path.join(ROOT, 'build', 'runtime.json'))
    print('built build\\host64.exe; run: build\\host64.exe --game "%s" ...' % BUILD['game'])


def host64_gl(env):
    """host64 drawing with the OpenGL back end (gfx_gl.c) in place of Direct3D 12: build/host64-gl.exe."""
    objs = game_objects(env)
    sdl_inc, sdl_lib = sdl3()
    # the render queue: GL's context is its render thread's, and the game calls from several threads
    queue = ['/DGFX_QUEUE']
    objs += compile_stale(env, PORTABLE + HOST_BASE + GL_SOURCES + ['runtime\\portable\\gfx\\gfx_queue.c'], 'build\\host64-gl',
                          sdl_inc + HOST_INCLUDES, CFLAGS64 + GL_CFLAGS + queue)
    objs += addon_objects(env, CFLAGS64 + queue, 'build\\host64-gl')
    libs = [lib for lib in HOST_LIBS if lib not in GFX_LIBS]
    objs.append(host_resources(env, 'build\\host64-gl'))
    run(['link', '/nologo', '/OUT:build\\host64-gl.exe', '/MANIFEST:NO', '/MAP:build\\host64-gl.map', '/MACHINE:X64', sdl_lib] + libs + objs, env)
    shutil.copy(os.path.join(SDL3, 'lib', 'x64', 'SDL3.dll'), os.path.join(ROOT, 'build'))
    buildinfo.stamp(os.path.join(ROOT, 'build', 'runtime.json'))
    print('built build\\host64-gl.exe; run: build\\host64-gl.exe --game "%s" ...' % BUILD['game'])


def host64_headless(env):
    """host64 with the null graphics back end: nothing drawn, the frame profile kept (FFXI_PROFILE=1)."""
    objs = game_objects(env)
    sdl_inc, sdl_lib = sdl3()
    objs += compile_stale(env, PORTABLE + HOST_BASE + ['runtime\\portable\\gfx\\gfx_null.c'], 'build\\headless', sdl_inc + HOST_INCLUDES,
                          CFLAGS64)
    objs += addon_objects(env, CFLAGS64, 'build\\headless')
    libs = [lib for lib in HOST_LIBS if lib not in GFX_LIBS]
    objs.append(host_resources(env, 'build\\headless'))
    run(['link', '/nologo', '/OUT:build\\host64-headless.exe', '/MANIFEST:NO', '/MACHINE:X64', sdl_lib] + libs + objs, env)
    shutil.copy(os.path.join(SDL3, 'lib', 'x64', 'SDL3.dll'), os.path.join(ROOT, 'build'))
    print('built build\\host64-headless.exe')


# The UWP app (platforms/xbox/) links the game as a library:
#   - the dynamic CRT (/MD), which UWP apps must use
#   - no SDL3: sdl_uwp.c replaces it, and SDL3's headers still give the types
#   - the sign-in's TLS from the app
#   - host64's main renamed host_main for the app to call
# The app's link against WindowsApp.lib alone checks which Win32 calls UWP
# allows.
UWP_CFLAGS = [f for f in CFLAGS64 if f != '/MT'] + ['/MD', '/DFFXI_UWP']


def uwp_lib(env):
    """build/uwp/ffxi_uwp.lib: host64 for the UWP app, drawing with Direct3D 12 on its CoreWindow."""
    translate()
    gen = ['generated\\all\\' + f for f in sorted(os.listdir(os.path.join(ROOT, 'generated', 'all'))) if f.endswith('.c')]
    gen_ffxi = ['generated\\ffxi\\' + f for f in sorted(os.listdir(os.path.join(ROOT, 'generated', 'ffxi'))) if f.endswith('.c')]
    objs = compile_stale(env, gen, 'build\\uwp\\all', ['/I', 'generated\\all'], UWP_CFLAGS)
    objs += compile_stale(env, gen_ffxi, 'build\\uwp\\ffxi', ['/I', 'generated\\ffxi'], UWP_CFLAGS)
    sdl_inc = ['/I', os.path.join(SDL3, 'include')]
    # the sign-in screen as on every other host, drawn on the app's CoreWindow
    host = HOST_SOURCES + ['platforms\\xbox\\sdl_uwp.c']
    rt_shaders(env)
    objs += compile_stale(env, PORTABLE + host, 'build\\uwp\\host', sdl_inc + HOST_INCLUDES + ['/Dmain=host_main'], UWP_CFLAGS)
    objs += addon_objects(env, UWP_CFLAGS, 'build\\uwp', uwp=True)
    run(['lib', '/nologo', '/OUT:build\\uwp\\ffxi_uwp.lib'] + objs, env)
    print('built build\\uwp\\ffxi_uwp.lib')


def gfxtest(env):
    """The back end alone (gfx_test), then the D3D8 front end on it through its COM thunks (d3d8_test)."""
    sdl_inc, sdl_lib = sdl3()
    rt_shaders(env)
    objs = compile_stale(env, GFX_SOURCES + ['tests\\gfx\\gfx_test.c'], 'build\\gfxtest', sdl_inc, CFLAGS64)
    run(['link', '/nologo', '/OUT:build\\gfx_test.exe', '/MACHINE:X64', sdl_lib] + GFX_LIBS + objs, env)
    shutil.copy(os.path.join(SDL3, 'lib', 'x64', 'SDL3.dll'), os.path.join(ROOT, 'build'))
    run(['build\\gfx_test.exe'], env)
    objs = compile_stale(env, PORTABLE + GFX_SOURCES + ['runtime\\portable\\winapi\\user32.c', 'runtime\\portable\\winapi\\input.c',
                                                        'runtime\\portable\\winapi\\d3d8.c', 'tests\\gfx\\d3d8_test.c'],
                         'build\\d3d8test', sdl_inc, CFLAGS64)
    run(['link', '/nologo', '/OUT:build\\d3d8_test.exe', '/MACHINE:X64', sdl_lib, 'synchronization.lib', 'advapi32.lib']
        + GFX_LIBS + objs, env)
    run(['build\\d3d8_test.exe'], env)


def gfxtest_gl(env):
    """gfx_test on the OpenGL back end (offscreen, in a hidden window's context): the scene effects' checks
    are left out, as the back end has none yet."""
    sdl_inc, sdl_lib = sdl3()
    # gfx_gl.c's FFXI_GL_PROGRAM_LOG writes through plat_win.c's file functions
    sources = GL_SOURCES + ['runtime\\portable\\plat_win.c',
                            'tests\\gfx\\gfx_test.c']
    objs = compile_stale(env, sources, 'build\\gfxtest-gl', sdl_inc,
                         CFLAGS64 + GL_CFLAGS)
    run(['link', '/nologo', '/OUT:build\\gfx_test_gl.exe', '/MACHINE:X64',
         sdl_lib, 'synchronization.lib'] + objs, env)
    shutil.copy(os.path.join(SDL3, 'lib', 'x64', 'SDL3.dll'), os.path.join(ROOT, 'build'))
    run(['build\\gfx_test_gl.exe'] + sys.argv[2:], env)


def heaptest(env):
    """Tests contended guest heap allocation without game data."""
    sources = ['runtime\\portable\\plat_win.c',
               'runtime\\portable\\gwin.c', 'tests\\runtime\\heap_lock_test.c']
    objs = compile_stale(env, sources, 'build\\heaptest', [], CFLAGS64)
    run(['link', '/nologo', '/OUT:build\\heap_lock_test.exe',
         '/MACHINE:X64', 'synchronization.lib'] + objs, env)
    run(['build\\heap_lock_test.exe'], env)


def sdltest(env):
    """Tests Xbox SDL focus, ticks and events without starting the app."""
    sdl_inc, _ = sdl3()
    objs = compile_stale(env, ['platforms\\xbox\\sdl_uwp.c',
                               'tests\\runtime\\sdl_uwp_test.c'],
                         'build\\sdltest', sdl_inc, CFLAGS64)
    run(['link', '/nologo', '/OUT:build\\sdl_uwp_test.exe',
         '/MACHINE:X64'] + objs, env)
    run(['build\\sdl_uwp_test.exe'], env)


def main():
    what = sys.argv[1] if len(sys.argv) > 1 else 'difftest'
    targets = {'difftest': difftest, 'host': host, 'boot64': boot64, 'host64': host64, 'host64-gl': host64_gl,
               'host64-headless': host64_headless, 'uwp-lib': uwp_lib,
               'gfxtest': gfxtest, 'gfxtest-gl': gfxtest_gl,
               'heaptest': heaptest, 'sdltest': sdltest}
    if what not in targets:
        raise SystemExit('targets: ' + ', '.join(targets))
    env = msvc_env('x64' if what in ('boot64', 'host64', 'host64-gl', 'host64-headless', 'uwp-lib', 'gfxtest',
                                     'gfxtest-gl', 'heaptest',
                                     'sdltest') else 'x86')
    # the others translate the game: they need the build prepare.py chose
    if what not in ('gfxtest', 'gfxtest-gl', 'heaptest', 'sdltest'):
        if BUILD is None:
            buildinfo.current()  # exits: run tools/prepare.py first
        write_build_h()
    targets[what](env)


if __name__ == '__main__':
    main()
