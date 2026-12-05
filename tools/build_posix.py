"""Build driver for POSIX hosts (clang): arm64 macOS, and Linux too.

  python3 tools/build_posix.py prepare --game <FINAL FANTASY XI folder>
        identify the player's build (recomp/meta/builds.json) and unpack FFXiMain.dll and FFXi.dll into
        generated/ (Square Enix code: generated/ is gitignored, never committed)
  python3 tools/build_posix.py boot64 --game <folder>    the boot test (R3.1)
  python3 tools/build_posix.py host64 --game <folder>    the game host, with SDL3
  python3 tools/build_posix.py gfxtest                   the graphics back end and the D3D8 front end,
        offscreen, without the game (tests/gfx/gfx_test.c, tests/gfx/d3d8_test.c)
  python3 tools/build_posix.py vfstest                   the game's paths to host paths (runtime/portable/vfs.c),
        without the game (tests/runtime/vfs_test.c)
  python3 tools/build_posix.py keytest                   the graphics back ends' map hash and compare
  python3 tools/build_posix.py grasstest                 grass tufts
        (runtime/portable/gfx/gfx_key.h), without a GPU (tests/gfx/gfx_key_test.c)
  python3 tools/build_posix.py pacetest                  frame pacing
        (host/pace.c) against a made-up display, without the game
        (tests/host/pace_test.c)
  python3 tools/build_posix.py datuitest --game <folder>  the game's UI art read from its DATs (host/ui/datui.c):
        parse checks, and renders in build/datui/ (tests/host/datui_test.c)
  python3 tools/build_posix.py app --game <folder> [--server name] [--resolution WxH]
        [--menu-resolution WxH] [--window-mode 0-3] [--background picture] [--fullscreen-space 0|1]
        [--nameplates fix|off] [--nameplate-scale s] [--ui-aspect w:h|off] [--draw-distance k] [--lod near|game] [--cexi off|items|full] [--dats folder]
        [--sign-identity name]
        build/Final Fantasy XI.app: host64 with its libraries, ffxi.reg and the defaults above in
        its Info.plist (host/appdefaults.h), so it starts from Finder with no command line. The values
        go into the built app only: nothing names a server in the source.

  python3 tools/build_posix.py desktop --game <folder> [--server name]
        (Linux) build/host64 in the applications menu: xi-on-anything.desktop and its icon in
        ~/.local/share, named for host64's app id, so docks and window switchers show its icon.

  python3 tools/build_posix.py kit --out <dir>     (Linux) the kit: every library and every source that
        does not name a game build's addresses (build.h), built into static archives, and kit.json.
        platforms/linux/kit.sh makes it with zig, for x86_64 or aarch64
        Linux (the Steam Deck is x86_64).
  python3 tools/build_posix.py host64 --game <folder> --kit <dir>
        host64 from a kit: translates the player's DLLs and compiles only that and the sources that
        include build.h, then links against the kit. What the launcher runs on a Steam Deck, where
        zig is the only compiler (XI_CC="zig cc -target ...", XI_CXX="zig c++ -target ...").

The compilers are clang and clang++, or XI_CC and XI_CXX (each a command
line).

Builds the same sources as tools/build.py's boot64/host64 targets, with
plat_posix.c in place of plat_win.c. Needs clang (Xcode command line tools)
and python3 with capstone and pefile. SDL3 and mbedtls are vendored in
third_party/ and built with clang (tools/thirdparty.py). The game folder is
the retail "FINAL FANTASY XI" folder copied from a Windows install, with the
viewer folder from the same install next to it.
"""
import argparse
import concurrent.futures
import glob
import json
import os
import platform
import shlex
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import build  # noqa: E402  (constants and source lists; nothing Windows-only runs on import)
import buildinfo  # noqa: E402
import thirdparty  # noqa: E402

ROOT = build.ROOT
GEN_FFXI_IMAGE = build.FFXI_IMAGE
CC, CXX = thirdparty.CC, thirdparty.CXX


def _cc_info(cc):
    """Returns (is_zig, is_x86_64_linux) for the configured C compiler."""
    if sys.platform != 'linux' or platform.machine() not in ('x86_64', 'AMD64'):
        return False, False
    cmd0 = cc[0]
    base = os.path.basename(cmd0)
    if any(k in cmd0 for k in ('emcc', 'eabi', 'none-elf', 'android')):
        return False, False
    text = ' '.join(cc)
    is_zig = 'zig' in base or base in ('zcc', 'zcxx')
    if os.path.isfile(cmd0) and os.path.getsize(cmd0) < 4096:
        try:
            with open(cmd0, 'rb') as f:
                head = f.read(4096)
            if head.startswith(b'#!'):
                script = head.decode('utf-8', 'replace')
                text = script + ' ' + text
                if 'zig ' in script or 'zig\t' in script:
                    is_zig = True
        except OSError:
            pass
    tokens = text.split()
    for i, tok in enumerate(tokens):
        if tok == '-target' and i + 1 < len(tokens):
            if not tokens[i + 1].startswith('x86_64'):
                return is_zig, False
    return is_zig, True


def _march_flags(cc):
    """x86-64 ISA target flags for native Linux builds (XI_MARCH)."""
    is_zig, is_x64 = _cc_info(cc)
    if not is_x64:
        return []
    arch = os.environ.get('XI_MARCH', 'x86-64-v3').strip()
    if not arch or arch.lower() in ('none', '0', 'off', 'false'):
        return []
    # zig cc treats '-' in -march= as feature removal; clang/gcc expect hyphens.
    if arch.startswith(('x86-64', 'x86_64')):
        arch = arch.replace('-', '_') if is_zig else arch.replace('_', '-')
    return ['-march=' + arch]


CFLAGS = [
    '-O3', '-DNDEBUG', '-std=c11', '-g', '-fno-omit-frame-pointer',
    '-fno-math-errno', '-DRT_GUEST_WINDOW', '-DRT_LOCAL_BASE',
    '-fno-strict-aliasing', '-I', 'runtime', '-I', 'runtime/portable',
    '-I', 'generated', '-I', 'third_party/stb',
]
if sys.platform != 'darwin':
    CFLAGS.append('-D_GNU_SOURCE')  # glibc hides POSIX (strdup, getaddrinfo, sigaction) under -std=c11
CFLAGS += _march_flags(CC)
CFLAGS += shlex.split(os.environ.get('XI_CFLAGS', ''))  # e.g. -DRT_WATERMARK
CFLAGS += thirdparty.PIE
PIE_LINK = ['-pie'] if thirdparty.PIE else []  # host64 above 4 GB (thirdparty.PIE)
# the generated C: every label and local is emitted whether used or not
GEN_WARNINGS = [
    '-Wno-unused-label', '-Wno-unused-variable', '-Wno-unused-but-set-variable',
    '-Wno-unused-function', '-Wno-unused-value', '-Wno-parentheses-equality',
    '-Wno-unreachable-code',
]
# Keep generated f_* functions out of .dynsym (-rdynamic) so intra-binary
# calls avoid PLT indirection while host/runtime FFI exports stay visible.
# Disable FP contraction so x87 mul+add stays bit-exact under FMA targets.
GEN_CFLAGS = ['-fvisibility=hidden', '-ffp-contract=off', '-DRT_FAST_INDIRECT']
# POSIX sampling profiler (desktop Linux/macOS only; Switch/Wii/Web skip it).
SAMPLER_SOURCES = ['runtime/portable/sampler_posix.c']
# the graphics back end: Metal on macOS (R3.2), Vulkan elsewhere.
# XI_GFX=vulkan on macOS builds build/host64-vk with Vulkan (MoltenVK or
# KosmicKrisp), beside the Metal build.
VK_ON_MAC = (sys.platform == 'darwin' and
             os.environ.get('XI_GFX') == 'vulkan')
HOST64 = 'build/host64-vk' if VK_ON_MAC else 'build/host64'
GFX_QUEUE = (sys.platform != 'darwin' and
             os.environ.get('XI_GFX_QUEUE', '1').lower()
             not in ('0', 'off', 'false'))
# the back end's own flags, for the host's sources only: the game's objects
# serve both builds
GFX_CFLAGS = (['-DXI_GFX_METAL'] if sys.platform == 'darwin' and
              not VK_ON_MAC else ['-DXI_GFX_VULKAN'])
if GFX_QUEUE:
    GFX_CFLAGS.append('-DGFX_QUEUE')
if sys.platform == 'darwin' and not VK_ON_MAC:
    GFX_SOURCES = ['runtime/portable/gfx/gfx_fx.c', 'runtime/portable/gfx/gfx_scene.c', 'runtime/portable/gfx/gfx_msl.c', 'runtime/portable/gfx/gfx_msl_shaders.c',
                   'runtime/portable/gfx/gfx_upscale.c',
                   'runtime/portable/gfx/gfx_metal.m']
    GFX_LIBS = ['-framework', 'Metal', '-framework', 'QuartzCore', '-framework', 'Foundation',
                '-weak_framework', 'MetalFX',  # MetalFX: the upscaler (macOS 13 on)
                # Security: the sign-in screen's saved passwords
                '-framework', 'Security',
                # zlib: FFXI_FRAME_DUMP's PNGs
                '-lz']
else:
    # Vulkan 1.3 (gfx_vulkan.c), its shaders compiled with glslang, memory through VMA (third_party/vma)
    GFX_SOURCES = ['runtime/portable/gfx/gfx_fx.c', 'runtime/portable/gfx/gfx_scene.c', 'runtime/portable/gfx/gfx_msl.c', 'runtime/portable/gfx/gfx_msl_shaders.c',
                   'runtime/portable/gfx/gfx_vulkan.c', 'runtime/portable/gfx/gfx_vma.cpp', 'third_party/volk/volk.c']
    if GFX_QUEUE:
        GFX_SOURCES.append('runtime/portable/gfx/gfx_queue.c')
    GLSLANG = ['-lglslang-default-resource-limits', '-lglslang', '-lSPIRV',
               '-lMachineIndependent', '-lGenericCodeGen', '-lOSDependent',
               '-lSPIRV-Tools-opt', '-lSPIRV-Tools']
    if VK_ON_MAC:
        # Apple's linker: no groups needed, libc++, dlopen in libSystem
        GFX_LIBS = GLSLANG + ['-lc++', '-lpthread', '-lm',
                              '-framework', 'Security']
    else:
        GFX_LIBS = (['-Wl,--start-group'] + GLSLANG +
                    ['-Wl,--end-group', '-lstdc++', '-lpthread', '-ldl',
                     '-lm'])
    VK_INC = ['-I', 'third_party/vma', '-I', 'third_party/volk']
    if VK_ON_MAC:
        GFX_CFLAGS.extend(VK_INC)
        # SDL3 makes the window's surface: it needs the headers too
        if not thirdparty.vulkan_headers():
            raise SystemExit('XI_GFX=vulkan: no Vulkan headers '
                             '(include/vulkan/vulkan.h) in XI_DEPS or '
                             '/opt/homebrew')
    else:
        CFLAGS += VK_INC
    # XI_DEPS: a prefix with SDL3 and glslang built for the kit
    # (platforms/linux/kit.sh), else the system's. On macOS: Homebrew's
    # prefix, else /usr/local (the Vulkan SDK's).
    DEPS = os.environ.get('XI_DEPS')
    if not DEPS and VK_ON_MAC:
        DEPS = next((d for d in ('/opt/homebrew', '/usr/local')
                     if os.path.exists(d + '/lib/libglslang.a')), None)
        if not DEPS:
            raise SystemExit('XI_GFX=vulkan: no glslang (libglslang.a) in '
                             'XI_DEPS, /opt/homebrew or /usr/local')
    if DEPS:
        (GFX_CFLAGS if VK_ON_MAC else CFLAGS).extend(
            ['-I', os.path.join(DEPS, 'include')])
        GFX_LIBS = ['-L' + os.path.join(DEPS, 'lib')] + GFX_LIBS
        # glslang before 13 (an older Vulkan SDK) has this one too
        if os.path.exists(os.path.join(DEPS, 'lib', 'libOGLCompiler.a')):
            GFX_LIBS.append('-lOGLCompiler')
HOST_SOURCES = ['runtime/portable/winapi/user32.c', 'runtime/portable/winapi/d3d8.c', 'runtime/portable/winapi/dsound.c',
                'runtime/portable/winapi/input.c', 'runtime/portable/winapi/dinput.c', 'runtime/portable/winapi/ws2.c', 'host/host64.c',
                'host/signin/lsb_login.c', 'host/ui/datui.c', 'host/ui/uidraw.c', 'host/modern.c', 'host/padmap.c', 'host/cexi.c', 'host/discord.c', 'host/frame.c', 'host/scene.c', 'host/ps2fix.c', 'host/texload.c', 'host/texcache.c', 'host/signin/signin.c', 'host/sewave.c', 'host/ui/ui_art.c', 'host/ui/vicons.c', 'host/signin/keychain.c', 'host/appdefaults.c',
                'runtime/portable/geometry/geometry_hooks.c',
                'host/frametrace.c', 'host/pace.c',
                'host/kzpose.c', 'host/kzpose_core.c', 'host/kzpose_fast.c',
                'host/kzpose_trace.c', 'host/calclight.c', 'host/envfast.c',
                'host/mathfast.c', 'host/ftol.c', 'host/uifast.c',
                'host/uipkt.c', 'host/kzdraw.c'] + GFX_SOURCES
# the addon host (host/addons/, docs/addons.md): C, C++ (ImGui) and its embedded Lua
ADDON_SOURCES = sorted('host/addons/' + f for f in os.listdir(os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'host', 'addons'))
                       if f.endswith('.c') or f.endswith('.cpp')) + ['generated/addons_lua.c']
ADDON_LIBS = ('luajit', 'imgui', 'luasocket', 'lfs', 'sqlite')
# The PlayOnline sign-in is not in this repository. XI_POL names a folder
# whose xi-build.json lists the C sources to compile (one implements
# host/signin/signin_pol.h) and the Rust crate to link. The sign-in screen
# then offers PlayOnline as a method.
def pol(rust_target=None, out=None, env=None):
    """Returns the PlayOnline sign-in's sources, flags and archives to link.

    The flags are for its sources and ours. Its crate is built for
    rust_target into out. Returns ([], [], []) without XI_POL. XI_POL's
    xi-build.json names the C sources and the crate. For a prebuilt client
    it has "prebuilt": {rust_target: [static libraries]} and no sources.
    """
    folder = os.environ.get('XI_POL')
    if not folder:
        return [], [], []
    folder = os.path.abspath(os.path.expanduser(folder))
    # Windows' extended-length form (\\?\D:\...), which the launcher's resource folder has there: Windows
    # parses nothing below it, so the '/' in "aarch64-linux-android/libxipol.a" would be no separator
    if folder.startswith('\\\\?\\') and not folder.upper().startswith('\\\\?\\UNC\\'):
        folder = folder[4:]
    try:
        with open(os.path.join(folder, 'xi-build.json')) as f:
            m = json.load(f)
    except OSError as e:
        raise SystemExit('XI_POL=%s: %s' % (folder, e))
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    # a prebuilt client (what the launcher ships): its static libraries for this target, no sources
    if 'prebuilt' in m:
        libs = m['prebuilt'].get(rust_target or '')
        if not libs:
            raise SystemExit('XI_POL=%s has no PlayOnline client for %s' % (folder, rust_target))
        libs = [os.path.join(folder, *a.split('/')) for a in libs]
        missing = [a for a in libs if not os.path.isfile(a)]
        if missing:
            raise SystemExit('XI_POL=%s has no %s' % (folder, ', '.join(missing)))
        return [], ['-DFFXI_POL', '-I', os.path.join(root, 'host')], libs
    sources = [os.path.join(folder, *s.split('/')) for s in m['sources']]
    manifest = os.path.join(folder, m['crate'], 'Cargo.toml')
    missing = [s for s in sources + [manifest] if not os.path.isfile(s)]
    if missing:
        raise SystemExit('XI_POL=%s has no %s' % (folder, ', '.join(missing)))
    target_dir = os.path.join(out or os.path.join(root, 'build'), 'pol')
    cmd = ['cargo', 'build', '--release', '--manifest-path', manifest, '--target-dir', target_dir] + (
        ['--target', rust_target] if rust_target else [])
    print('>', ' '.join(cmd), flush=True)
    subprocess.check_call(cmd, env=dict(os.environ, **(env or {})))
    archive = os.path.join(target_dir, *([rust_target] if rust_target else []), 'release', m['lib'])
    return sources, ['-DFFXI_POL', '-I', folder, '-I', os.path.join(root, 'host')], [archive]


# Keep the PlayOnline client out of what a build exports. Hosts export their
# own symbols for the addons' FFI (-export_dynamic). So its sources compile
# with hidden visibility, its crate links hidden (load_hidden /
# exclude-libs), and the shipped app is stripped of local symbols and debug
# information, which name its functions. The unstripped build stays beside
# it for debugging.
POL_CFLAGS = ['-fvisibility=hidden', '-g0']


def posix(p):
    return p.replace('\\', '/')


PORTABLE = [posix(p).replace('plat_win.c', 'plat_posix.c') for p in build.PORTABLE]


def run(cmd, **kw):
    line = ' '.join(shlex.quote(c) for c in cmd)
    print('>', line if len(line) < 200 else line[:200] + ' ...')
    subprocess.check_call(cmd, cwd=ROOT, **kw)


# FFXI_PROGRESS=1 (tools/setup.py): the phases and the compile's progress as lines of their own
PROGRESS = bool(os.environ.get('FFXI_PROGRESS'))


def phase(name):
    if PROGRESS:
        print('@phase ' + name, flush=True)


def sdl():
    """SDL3 from third_party/sdl3: (compile flags, link flags)."""
    thirdparty.build('sdl3')
    return thirdparty.flags('sdl3'), thirdparty.libs('sdl3')


def tls():
    """mbedtls from third_party/mbedtls (the LandSandBoat sign-in's TLS, host/signin/lsb_login.c)."""
    thirdparty.build('mbedtls')
    return thirdparty.flags('mbedtls'), thirdparty.libs('mbedtls')


def compile_stale(sources, objdir, extra):
    """Compiles every out-of-date source in parallel and returns the objects.

    An object is out of date (build.gcc_out_of_date) when it is missing or
    older than its source or any header in its -MMD depfile <object>.d.

    All sources are recompiled when objdir's objects used other flags (its
    .flags file). Dates alone would leave position-dependent objects in a
    position-independent host64. The old objects are deleted and the new
    flags recorded first, so an interrupted rebuild resumes where it stopped.
    A folder without .flags is assumed to match these flags, except where
    they are position-independent (Linux, thirdparty.PIE).
    """
    os.makedirs(os.path.join(ROOT, objdir), exist_ok=True)
    flags_file = os.path.join(ROOT, objdir, '.flags')
    want = json.dumps(CC + CXX + CFLAGS + extra)
    try:
        with open(flags_file) as f:
            recorded = f.read()
    except OSError:
        recorded = None
    if recorded != want:
        if recorded is not None or thirdparty.PIE:
            for s in sources:
                obj = os.path.join(ROOT, objdir, os.path.splitext(os.path.basename(s))[0] + '.o')
                if os.path.exists(obj):
                    os.remove(obj)
        with open(flags_file, 'w') as f:
            f.write(want)
    objs, jobs = [], []
    for s in sources:
        obj = os.path.join(objdir, os.path.splitext(os.path.basename(s))[0] + '.o')
        objs.append(obj)
        deps = obj[:-2] + '.d'
        if build.gcc_out_of_date(ROOT, os.path.join(ROOT, obj), os.path.join(ROOT, deps)):
            flags = CFLAGS + extra + (GEN_WARNINGS if s.startswith('generated/') else [])
            cc = CC
            if s.endswith('.m'):  # Objective-C: references counted by hand (gfx_metal.m)
                flags = [f for f in flags if f != '-std=c11'] + ['-fno-objc-arc']
            elif s.endswith('.cpp'):  # the addon host's ImGui side
                flags = [f for f in flags if f != '-std=c11'] + ['-std=c++17']
                cc = CXX
            jobs.append(cc + ['-c'] + flags + ['-MMD', '-MF', deps, s, '-o', obj])
    if jobs:
        print('compiling %d of %d' % (len(jobs), len(sources)))
        failed = []
        with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as ex:
            for n, (cmd, rc) in enumerate(zip(jobs, ex.map(lambda c: subprocess.call(c, cwd=ROOT), jobs)), 1):
                if rc:
                    failed.append(cmd[-3])
                if PROGRESS:
                    print('@progress %d %d' % (n, len(jobs)), flush=True)
        if failed:
            # once more, one at a time: zig's first compiles on a cold cache can trip over each other
            # (a player's first build on a Steam Deck); a real error fails again, alone
            retry = [cmd for cmd in jobs if cmd[-3] in failed]
            failed = [cmd[-3] for cmd in retry if subprocess.call(cmd, cwd=ROOT)]
        if failed:
            raise SystemExit('failed: ' + ', '.join(failed))
    return objs


def generated(sub):
    d = os.path.join(ROOT, 'generated', sub)
    return ['generated/%s/%s' % (sub, f) for f in sorted(os.listdir(d)) if f.endswith('.c')]


def prepare(game):
    run([sys.executable, 'tools/prepare.py', '--game', game])  # and FFXi.dll


def translate():
    if build.BUILD is None:
        raise SystemExit(
            'run: python3 tools/build_posix.py prepare --game <folder>')
    os.environ.setdefault('XI_TRANSLATE_FAST', '1')
    os.environ.setdefault('XI_RECOMP_X87CMP', '1')
    build.write_build_h()
    build.recomp('generated/all', ['--all'])


def boot64(game):
    translate()
    # objects live apart from the binaries (build/boot64 is the program); the translation's are
    # shared with host64
    objs = compile_stale(generated('all'), 'build/all64',
                         ['-I', 'generated/all'] + GEN_CFLAGS)
    objs += compile_stale(PORTABLE + ['tests/runtime/boot64.c'], 'build/obj/boot64', [])
    run(CC + ['-o', 'build/boot64'] + objs + ['-lm', '-lpthread'])
    run(['build/boot64', build.RETAIL, game])


def addons(make=True):
    """The addon host's libraries and embedded Lua: (compile flags, link flags). make=False: the flags
    alone (a kit has the libraries)."""
    if make:
        run([sys.executable, 'tools/embed_lua.py'])
    cflags, libs = ['-I', 'host/addons', '-DIMGUI_USER_CONFIG="imconfig_xi.h"'], []
    for name in ADDON_LIBS:
        if make:
            thirdparty.build(name)
        cflags += thirdparty.flags(name)
        libs += thirdparty.libs(name)
    return cflags, libs + (['-lc++'] if sys.platform == 'darwin' else ['-lstdc++', '-ldl'])


def names_build(s):
    """Whether a source of ours includes build.h (a game build's addresses): compiled per build."""
    with open(os.path.join(ROOT, s), errors='replace') as f:
        return '"build.h"' in f.read()


def kit(out):
    """Builds the Linux kit: host64 without the game, as static archives.

    For a machine whose only compiler is zig and only headers glibc's (the
    Steam Deck). Everything that is not Square Enix's code and does not name
    a build's addresses is built here. The rest (the translation, and the
    sources that include build.h, listed in kit.json) is compiled where the
    game files are (host64 --kit).
    """
    if sys.platform == 'darwin':
        raise SystemExit('the kit is for Linux')
    out = os.path.abspath(out)
    os.makedirs(os.path.join(out, 'lib'), exist_ok=True)
    sdl_cflags, sdl_libs = sdl()
    tls_cflags, tls_libs = tls()
    addon_cflags, addon_libs = addons()
    every = PORTABLE + HOST_SOURCES + ADDON_SOURCES + SAMPLER_SOURCES
    device = [s for s in every if not s.startswith('generated/') and names_build(s)]
    objs = compile_stale(
        [s for s in every if s not in device], 'build/kit-obj',
        sdl_cflags + tls_cflags + addon_cflags + GFX_CFLAGS)
    lib = os.path.join(out, 'lib', 'libxi.a')
    if os.path.exists(lib):
        os.remove(lib)
    run(['ar', 'rcs', lib] + objs)
    # the libraries host64 links: ours, then the archives named in the link flags, copied in
    libs = ['libxi.a']
    for flag in tls_libs + addon_libs + sdl_libs + GFX_LIBS:
        path = None
        if flag.endswith('.a') and os.path.exists(flag):
            path = flag
        elif flag.startswith('-l'):
            for d in [f[2:] for f in sdl_libs + GFX_LIBS if f.startswith('-L')]:
                if os.path.exists(os.path.join(d, 'lib%s.a' % flag[2:])):
                    path = os.path.join(d, 'lib%s.a' % flag[2:])
                    break
        if path and os.path.basename(path) not in libs:
            shutil.copyfile(path, os.path.join(out, 'lib', os.path.basename(path)))
            libs.append(os.path.basename(path))
    # the commit whose sources go with the kit (the launcher downloads them): XI_COMMIT, else the checkout's
    commit = os.environ.get('XI_COMMIT') or subprocess.run(['git', 'rev-parse', 'HEAD'], cwd=ROOT, capture_output=True,
                                                           text=True).stdout.strip()
    with open(os.path.join(ROOT, 'runtime.json')) as f:
        runtime = json.load(f)
    manifest = {
        'commit': commit,
        # kit.sh builds the kit on the machine it is for
        'arch': platform.machine(),
        'runtime': runtime,
        'cc': ' '.join(CC),
        'libs': libs,
        'system': ['-lpthread', '-ldl', '-lm'],
        'device_sources': device,
        'pie': bool(thirdparty.PIE),  # its archives position-independent: host64 --kit links -pie
        'gfx_queue': GFX_QUEUE,
        'fast_indirect': True,
    }
    with open(os.path.join(out, 'kit.json'), 'w') as f:
        json.dump(manifest, f, indent=1)
    print('kit in %s: %d libraries, %d sources left for the device' % (out, len(libs), len(device)))


def host64_kit(game, kitdir):
    """host64 from a kit (kit()): the translation and the build.h sources compiled here, the rest linked
    from the kit's archives."""
    kitdir = os.path.abspath(kitdir)
    with open(os.path.join(kitdir, 'kit.json')) as f:
        k = json.load(f)
    if PIE_LINK and not k.get('pie'):
        raise SystemExit('%s: a kit from before host64 was position-independent (#74): get the kit for these sources'
                         % kitdir)
    translate()
    run([sys.executable, 'recomp/recomp.py', '--meta', build.FFXI_META, '--image', GEN_FFXI_IMAGE, '--retail',
         build.FFXI_RETAIL, '--module', 'ffxi', '--out', 'generated/ffxi', '--all'])
    phase('compile')
    gen_flags = [
        f for f in GEN_CFLAGS
        if f != '-DRT_FAST_INDIRECT' or k.get('fast_indirect')
    ]
    objs = compile_stale(generated('all'), 'build/all64',
                         ['-I', 'generated/all'] + gen_flags)
    objs += compile_stale(generated('ffxi'), 'build/ffxi64',
                          ['-I', 'generated/ffxi'] + gen_flags)
    # the headers: SDL3's public ones are the same on every platform (third_party/sdl3/include)
    addon_cflags, _ = addons(make=False)
    kit_gfx = ['-DXI_GFX_VULKAN'] + (['-DGFX_QUEUE']
                                     if k.get('gfx_queue') else [])
    inc = (['-I', 'third_party/sdl3/include'] + thirdparty.flags('mbedtls') +
           addon_cflags + kit_gfx)
    # and host/kit_mem.c: compiler_rt's memcpy, memcmp and the rest local to host64, so its libraries use
    # glibc's. In the same call: the folder's .flags records one set, and another would rebuild them all
    objs += compile_stale(k['device_sources'] + ['host/kit_mem.c'], 'build/obj/host64-kit', inc)
    libs = [os.path.join(kitdir, 'lib', l) for l in k['libs'] if l != 'libxi.a']
    # libxi.a whole, as the other builds link every object: addons find win32_ffi.c's and gdifont_ffi.c's
    # functions by name (ffi.C), so nothing references them and an archive would leave them out
    xi = ['-Wl,--whole-archive', os.path.join(kitdir, 'lib', 'libxi.a'), '-Wl,--no-whole-archive']
    run(CXX + PIE_LINK + ['-o', 'build/host64'] + objs + xi + ['-Wl,--start-group'] + libs + ['-Wl,--end-group'] + k['system'] +
        ['-rdynamic'])
    buildinfo.stamp(os.path.join(ROOT, 'build', 'runtime.json'))
    print('built build/host64 from the kit; run: build/host64 --game %s --server <name>' % shlex.quote(game))


def host64(game):
    translate()
    run([sys.executable, 'recomp/recomp.py', '--meta', build.FFXI_META, '--image', GEN_FFXI_IMAGE, '--retail',
         build.FFXI_RETAIL, '--module', 'ffxi', '--out', 'generated/ffxi', '--all'])
    sdl_cflags, sdl_libs = sdl()
    tls_cflags, tls_libs = tls()
    phase('compile')
    objs = compile_stale(generated('all'), 'build/all64',
                         ['-I', 'generated/all'] + GEN_CFLAGS)
    objs += compile_stale(generated('ffxi'), 'build/ffxi64',
                          ['-I', 'generated/ffxi'] + GEN_CFLAGS)
    addon_cflags, addon_libs = addons()
    objdir = 'build/obj/host64-vk' if VK_ON_MAC else 'build/obj/host64'
    objs += compile_stale(
        PORTABLE + HOST_SOURCES + ADDON_SOURCES + SAMPLER_SOURCES, objdir,
        sdl_cflags + tls_cflags + addon_cflags + GFX_CFLAGS)
    # -export_dynamic: addons' ffi.C finds D3DX and Win32 (host/addons/d3d_ffi.c, win32_ffi.c) with
    # dlsym(RTLD_DEFAULT), so their symbols stay in the executable's export table
    export = ['-Wl,-export_dynamic'] if sys.platform == 'darwin' else ['-rdynamic']
    libs = sdl_libs + tls_libs + addon_libs + GFX_LIBS + ['-lm', '-lpthread']
    if sys.platform == 'darwin':  # Apple's linker warns of a library twice
        libs = [f for i, f in enumerate(libs)
                if not f.startswith('-l') or f not in libs[:i]]
    run(CC + PIE_LINK + ['-o', HOST64] + objs + libs + export)
    buildinfo.stamp(os.path.join(ROOT, 'build', 'runtime.json'))
    print(f'built {HOST64}; run: {HOST64} --game {shlex.quote(game)} '
          '--server <name>')


def gfxtest():
    """The back end alone (gfx_test), then the D3D8 front end on it through its COM thunks (d3d8_test)."""
    sdl_cflags, sdl_libs = sdl()
    # gfx_test and d3d8_test include raw gfx.h and test the back end directly
    # without the render queue.
    gfx = [s for s in GFX_SOURCES if not s.endswith('/gfx_queue.c')]
    objs = compile_stale(gfx + ['tests/gfx/gfx_test.c'], 'build/gfxtest',
                         sdl_cflags)
    run(CC + ['-o', 'build/gfx_test'] + objs + sdl_libs + GFX_LIBS)
    run(['build/gfx_test'])
    objs = compile_stale(
        PORTABLE + gfx + [
            'runtime/portable/winapi/user32.c',
            'runtime/portable/winapi/input.c',
            'runtime/portable/winapi/d3d8.c',
            'tests/gfx/d3d8_test.c',
        ],
        'build/d3d8test',
        sdl_cflags,
    )
    run(CC + ['-o', 'build/d3d8_test'] + objs + sdl_libs + GFX_LIBS + ['-lm', '-lpthread'])
    run(['build/d3d8_test'])


def vfstest():
    """runtime/portable/vfs.c on this host, with plat_posix.c: tests/runtime/vfs_test.c."""
    os.makedirs(os.path.join(ROOT, 'build'), exist_ok=True)
    run(CC + CFLAGS + ['-o', 'build/vfs_test', 'tests/runtime/vfs_test.c', 'runtime/portable/vfs.c', 'runtime/portable/plat_posix.c',
                       '-lpthread'])
    run(['build/vfs_test'])


def grasstest():
    """runtime/portable/gfx/gfx_grass.h on this host: tests/gfx/grass_test.c."""
    os.makedirs(os.path.join(ROOT, 'build'), exist_ok=True)
    run(CC + CFLAGS + ['-o', 'build/grass_test', 'tests/gfx/grass_test.c',
                       '-lm'])
    run(['build/grass_test'])


def keytest():
    """runtime/portable/gfx/gfx_key.h on this host: tests/gfx/gfx_key_test.c."""
    os.makedirs(os.path.join(ROOT, 'build'), exist_ok=True)
    run(CC + CFLAGS + ['-o', 'build/gfx_key_test', 'tests/gfx/gfx_key_test.c'])
    run(['build/gfx_key_test'])


def pacetest():
    """host/pace.c against a made-up display: tests/host/pace_test.c."""
    os.makedirs(os.path.join(ROOT, 'build'), exist_ok=True)
    run(CC + CFLAGS + ['-I', 'host', '-o', 'build/pace_test',
                       'tests/host/pace_test.c', 'host/pace.c', '-lm'])
    run(['build/pace_test'])


DESKTOP_ID = 'xi-on-anything'  # host64's app id on Linux (host64.c XI_APP_ID)
DESKTOP_MARK = 'X-XI-Source-Build=true'  # an entry this wrote, not the launcher's (install.sh)


def desktop_quote(arg):
    """One Exec= argument, quoted as the Desktop Entry spec asks: escaped inside its quotes, then
    every backslash doubled, as the value is unescaped as a string before it is split."""
    arg = arg.replace('%', '%%')
    if not any(c in arg for c in ' \t\n"\'\\><~|&;$*?#()`'):
        return arg
    return '"%s"' % ''.join('\\' + c if c in '"`$\\' else c for c in arg).replace('\\', '\\\\')


def desktop(game, server):
    """(Linux) Adds build/host64 to the applications menu.

    Writes xi-on-anything.desktop with the game's icon, named for host64's
    app id, so docks and window switchers show the icon for its windows.
    Icon= is the file's path, not a theme name. Shells that index icon
    themes once at login (Omarchy's switcher) would show nothing for a theme
    icon installed later.
    """
    if sys.platform == 'darwin':
        raise SystemExit('the desktop entry is for Linux (macOS: the app target)')
    exe = os.path.join(ROOT, 'build', 'host64')
    if not os.path.exists(exe):
        raise SystemExit('no build/host64: build it first (host64 --game <folder>)')
    data = os.environ.get('XDG_DATA_HOME') or os.path.expanduser('~/.local/share')
    entry = os.path.join(data, 'applications', DESKTOP_ID + '.desktop')
    if os.path.exists(entry):
        with open(entry, errors='replace') as f:
            if DESKTOP_MARK not in f.read():
                raise SystemExit('%s is the launcher\'s (install.sh): left as it is' % entry)
    icon = os.path.join(data, 'icons', DESKTOP_ID + '.png')
    os.makedirs(os.path.dirname(icon), exist_ok=True)
    shutil.copyfile(os.path.join(ROOT, 'assets', 'icon.png'), icon)
    cmd = [exe, '--game', game] + (['--server', server] if server else [])
    os.makedirs(os.path.dirname(entry), exist_ok=True)
    # written beside it and renamed over it: shells watch the folder, which an edit in place does not
    # change, and would keep showing the entry as they first read it
    with open(entry + '.tmp', 'w') as f:
        f.write('[Desktop Entry]\nType=Application\nName=%s\nComment=FINAL FANTASY XI, built from %s\n'
                'Exec=%s\nIcon=%s\nStartupWMClass=%s\nCategories=Game;\nTerminal=false\n%s\n'
                % (APP_NAME, ROOT, ' '.join(desktop_quote(a) for a in cmd), icon, DESKTOP_ID, DESKTOP_MARK))
    os.replace(entry + '.tmp', entry)
    print('installed %s and %s' % (entry, icon))


def datuitest(game):
    """host/ui/datui.c against the install's DATs; renders the windows and lobby into build/datui/."""
    os.makedirs(os.path.join(ROOT, 'build', 'datui'), exist_ok=True)
    run(['clang', '-O2', '-std=c11', '-Wall', '-I', 'host', '-o', 'build/datui_test', 'tests/host/datui_test.c',
         'host/ui/datui.c', '-lm'])
    run(['build/datui_test', '--game', game, '--out', 'build/datui'])


APP_NAME = 'Final Fantasy XI'


def plist_escape(v):
    return str(v).replace('&', '&amp;').replace('<', '&lt;').replace('>', '&gt;')


def bundle_dylibs(exe, frameworks):
    """Copies the non-system libraries exe links (and theirs) into frameworks and points exe at
    them through @rpath, so the app runs without Homebrew."""
    os.makedirs(frameworks, exist_ok=True)
    def deps(path):
        out = subprocess.check_output(['otool', '-L', path], text=True).splitlines()[1:]
        return [l.split()[0] for l in out if l.strip()]
    todo, seen = [exe], set()
    while todo:
        img = todo.pop()
        for d in deps(img):
            name = os.path.basename(d)
            if not (d.startswith('/opt/') or d.startswith('/usr/local/')):
                continue
            dst = os.path.join(frameworks, name)
            if name not in seen:
                seen.add(name)
                shutil.copy(d, dst)
                os.chmod(dst, 0o755)
                subprocess.check_call(['install_name_tool', '-id', '@rpath/' + name, dst])
                todo.append(dst)
            if img != dst:
                subprocess.check_call(['install_name_tool', '-change', d, '@rpath/' + name, img])
    subprocess.check_call(['install_name_tool', '-add_rpath', '@executable_path/../Frameworks', exe])
    return sorted(seen)


# A self-signed code-signing certificate in the login keychain, made once
# per machine (docs/building.md). Signed with it, every build of the app is
# the same app to macOS, so the keychain's "Always Allow" for its saved
# passwords survives rebuilds. Ad hoc otherwise.
LOCAL_IDENTITY = 'FFXI Local Code Signing'


def signing_identity(given):
    if given or os.environ.get('FFXI_SIGN_IDENTITY'):
        return given or os.environ['FFXI_SIGN_IDENTITY']
    found = subprocess.run(['security', 'find-certificate', '-c', LOCAL_IDENTITY], capture_output=True)
    return LOCAL_IDENTITY if found.returncode == 0 else '-'


def app(game, a):
    """host64 as build/Final Fantasy XI.app, with the first-run defaults in its Info.plist."""
    host64(game)
    phase('app')
    bundle = os.path.join(ROOT, 'build', APP_NAME + '.app')
    shutil.rmtree(bundle, ignore_errors=True)
    contents = os.path.join(bundle, 'Contents')
    macos, res = os.path.join(contents, 'MacOS'), os.path.join(contents, 'Resources')
    os.makedirs(macos)
    os.makedirs(res)
    exe = os.path.join(macos, APP_NAME)
    shutil.copy(os.path.join(ROOT, 'build', 'host64'), exe)
    shutil.copy(os.path.join(ROOT, 'assets', 'ffxi.reg'), res)
    shutil.copy(os.path.join(ROOT, 'platforms', 'macos', 'icon.icns'), res)
    shutil.copy(os.path.join(ROOT, 'build', 'runtime.json'), res)  # the launcher's rebuild check
    shutil.copytree(os.path.join(ROOT, 'assets', 'textures'), os.path.join(res, 'textures'))  # bundled hi-res packs
    keys = {'FFXIGameFolder': game}
    if a.server:
        keys['FFXIServer'] = a.server
    if a.resolution:
        keys['FFXIResolution'] = a.resolution
    if a.menu_resolution:
        keys['FFXIMenuResolution'] = a.menu_resolution
    if a.window_mode is not None:
        keys['FFXIWindowMode'] = a.window_mode
    if a.fullscreen_space is not None:
        keys['FFXIFullscreenSpace'] = a.fullscreen_space
    if a.nameplates:
        keys['FFXINameplates'] = a.nameplates
    if a.nameplate_scale:
        keys['FFXINameplateScale'] = a.nameplate_scale
    if a.ui_aspect:
        keys['FFXIUIAspect'] = a.ui_aspect
    if a.draw_distance:
        keys['FFXIDrawDistance'] = a.draw_distance
    if a.lod:
        keys['FFXILod'] = a.lod
    if a.cexi:
        keys['FFXICexi'] = a.cexi
    if a.dats:
        keys['FFXIDats'] = os.path.abspath(os.path.expanduser(a.dats))
    if a.background:
        # the sign-in screen reads PNG, JPEG and BMP; anything else (WebP) becomes a PNG
        src, ext = os.path.expanduser(a.background), os.path.splitext(a.background)[1].lower()
        name = 'background' + (ext if ext in ('.png', '.jpg', '.jpeg', '.bmp') else '.png')
        if name.endswith('.png') and ext != '.png':
            run(['sips', '-s', 'format', 'png', src, '--out', os.path.join(res, name)])
        else:
            shutil.copy(src, os.path.join(res, name))
        keys['FFXIBackground'] = name
    extra = ''.join('\t<key>%s</key>%s\n' % (k, '<integer>%d</integer>' % v if isinstance(v, int)
                                              else '<string>%s</string>' % plist_escape(v)) for k, v in keys.items())
    with open(os.path.join(contents, 'Info.plist'), 'w') as f:
        f.write(APP_INFO_PLIST.replace('@NAME@', APP_NAME).replace('@VERSION@', buildinfo.runtime()['version'])
                .replace('@EXTRA@', extra))
    libs = bundle_dylibs(exe, os.path.join(contents, 'Frameworks'))
    identity = signing_identity(a.sign_identity)
    run(['codesign', '--force', '--deep', '--sign', identity, bundle])
    if identity == '-':
        print('note: signed ad hoc: macOS asks again for the saved password after each rebuild; '
              'a code-signing identity in the keychain (%s) keeps its answer' % LOCAL_IDENTITY)
    print('built %s (%s bundled; defaults: %s)' % (bundle, ', '.join(libs) or 'no libraries',
                                                    ', '.join('%s=%s' % kv for kv in keys.items())))


# CFBundleIdentifier keeps the XI on Mac era id: changing it would reset Keychain "Always Allow"
# answers and saved settings on every existing install.
APP_INFO_PLIST = '''<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleExecutable</key><string>@NAME@</string>
	<key>CFBundleIdentifier</key><string>com.rubymatrix.xi-on-mac</string>
	<key>CFBundleName</key><string>@NAME@</string>
	<key>CFBundleDisplayName</key><string>@NAME@</string>
	<key>CFBundleIconFile</key><string>icon</string>
	<key>CFBundlePackageType</key><string>APPL</string>
	<key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
	<key>CFBundleShortVersionString</key><string>@VERSION@</string>
	<key>CFBundleVersion</key><string>1</string>
	<key>LSMinimumSystemVersion</key><string>12.0</string>
	<key>LSApplicationCategoryType</key><string>public.app-category.role-playing-games</string>
	<key>NSHighResolutionCapable</key><true/>
@EXTRA@</dict>
</plist>
'''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('target', choices=[
        'prepare', 'boot64', 'host64', 'gfxtest', 'vfstest', 'keytest',
        'grasstest', 'pacetest', 'datuitest', 'app', 'kit', 'desktop'])
    ap.add_argument('--out', default='build/kit')  # kit: where it goes
    ap.add_argument('--kit')  # host64: build from this kit
    ap.add_argument('--game', default=os.path.expanduser('~/SquareEnix/FINAL FANTASY XI'))
    # app: its first-run defaults (host/appdefaults.h)
    ap.add_argument('--server')
    ap.add_argument('--resolution')
    ap.add_argument('--menu-resolution')
    ap.add_argument('--window-mode', type=int, choices=[0, 1, 2, 3])
    ap.add_argument('--background')
    ap.add_argument('--sign-identity')
    ap.add_argument('--fullscreen-space', type=int, choices=[0, 1])
    ap.add_argument('--nameplates', choices=['fix', 'off'])
    ap.add_argument('--nameplate-scale')
    ap.add_argument('--draw-distance')
    ap.add_argument('--lod', choices=['near', 'game'])
    ap.add_argument('--cexi', choices=['off', 'items', 'full'])
    ap.add_argument('--ui-aspect')
    ap.add_argument('--dats')
    args = ap.parse_args()
    if args.target == 'gfxtest':
        return gfxtest()
    if args.target == 'vfstest':
        return vfstest()
    if args.target == 'keytest':
        return keytest()
    if args.target == 'grasstest':
        return grasstest()
    if args.target == 'pacetest':
        return pacetest()
    if args.target == 'kit':
        return kit(args.out)
    game = os.path.abspath(args.game)
    if not os.path.exists(os.path.join(game, 'FFXiMain.dll')):
        raise SystemExit('no FFXiMain.dll in %s (--game)' % game)
    if args.target == 'datuitest':
        return datuitest(game)
    if args.target == 'app':
        return app(game, args)
    if args.target == 'desktop':
        return desktop(game, args.server)
    if args.target == 'prepare':
        prepare(game)
    elif args.target == 'boot64':
        boot64(game)
    elif args.kit:
        host64_kit(game, args.kit)
    else:
        host64(game)


if __name__ == '__main__':
    main()
