"""Paths shared by the Nintendo Wii tools (build_wii.py).

The Wii needs devkitPPC and libogc from devkitPro. Its root is the first of
these that has both: DEVKITPRO, ~/devkitpro-wii (where
setup_wii_toolchain.py installs the locked toolchain), the root
switch_toolchain.py finds, /opt/devkitpro or C:/devkitPro, then the
newest-named /opt/devkitpro-*. Without one, build_wii.py runs itself in
devkitPro's Docker image, pinned below, so a Mac or a Linux box needs only
Docker. `build_wii.py toolchain-check` compares an install with the lock
(platforms/wii/toolchain/wii.lock.json).

XI_WII_BUILD_DIR is the output (default build/wii). XI_PPC_LINUX_CC is a
powerpc-linux-gnu GCC for the big-endian tests under qemu-ppc (default
powerpc-linux-gnu-gcc), and XI_QEMU_PPC the emulator (default qemu-ppc).
"""

import os
import shutil
import sys
from pathlib import Path

import switch_toolchain

ROOT = Path(__file__).resolve().parents[1]
EXE = '.exe' if sys.platform == 'win32' else ''
OUT = Path(os.environ.get('XI_WII_BUILD_DIR',
                          str(ROOT / 'build/wii'))).resolve()

# devkitPPC r50 (GCC 16.1.0) and libogc 3.1.0, as the lock pins them.
IMAGE = ('devkitpro/devkitppc@sha256:'
         '44cb1a920e1ec3ec7c06767493c3b85f8d643d6137cc4661f0201895ac6e4967')

# setup_wii_toolchain.py's default prefix (wii_lock.DEFAULT_PREFIX).
LOCKED_PREFIX = Path.home() / 'devkitpro-wii'


def candidates():
    """[(root, how it was found)], in the order devkitpro() tries them."""
    out = []
    env_root = os.environ.get('DEVKITPRO')
    # An msys2 path such as /opt/devkitpro is switch_toolchain.py's to map.
    if env_root and not (sys.platform == 'win32' and
                         env_root.startswith('/')):
        out.append((Path(env_root), 'DEVKITPRO'))
    out.append((LOCKED_PREFIX, "setup_wii_toolchain.py's default prefix"))
    found = switch_toolchain.devkitpro()
    if found:
        out.append((found, 'switch_toolchain.py'))
    out += [(Path('/opt/devkitpro'), 'the standard place'),
            (Path('C:/devkitPro'), 'the standard place')]
    # A pinned copy beside the usual one, which only a login shell's
    # DEVKITPRO would name.
    if Path('/opt').is_dir():
        out += [(p, '/opt/devkitpro-*')
                for p in sorted(Path('/opt').glob('devkitpro-*'),
                                reverse=True)]
    return out


def devkitpro(how=False):
    """devkitPro's root with devkitPPC and libogc in it, or None.

    how: return (root, how it was found), or (None, None).
    """
    for c, why in candidates():
        if ((c / 'devkitPPC/bin' / ('powerpc-eabi-gcc' + EXE)).exists()
                and (c / 'libogc/lib/wii/libogc.a').exists()):
            return (c.resolve(), why) if how else c.resolve()
    return (None, None) if how else None


DKP = devkitpro()
PPC = DKP / 'devkitPPC/bin' if DKP else None
LIBOGC = DKP / 'libogc' if DKP else None
PORTLIBS = DKP / 'portlibs/ppc' if DKP else None
PORTLIBS_WII = DKP / 'portlibs/wii' if DKP else None
TOOLS = DKP / 'tools/bin' if DKP else None


def env():
    """The environment for devkitPro's tools."""
    e = dict(os.environ)
    if DKP:
        e['DEVKITPRO'] = DKP.as_posix()
        e['DEVKITPPC'] = (DKP / 'devkitPPC').as_posix()
    return e


def tool(name):
    return str(PPC / ('powerpc-eabi-' + name + EXE))


def dkp_tool(name):
    return str(TOOLS / (name + EXE))


def docker():
    """The docker command, when devkitPro is not installed here."""
    return None if DKP else shutil.which('docker')


def require():
    if not DKP:
        raise SystemExit(
            'devkitPPC and libogc not found. python3 '
            'tools/setup_wii_toolchain.py installs the locked ones in '
            '~/devkitpro-wii, or set DEVKITPRO to an install, or install '
            'Docker and build_wii.py uses devkitPro\'s image.')


def linux_cc():
    """A powerpc-linux-gnu GCC (static, for qemu-ppc), or None."""
    return shutil.which(os.environ.get('XI_PPC_LINUX_CC',
                                       'powerpc-linux-gnu-gcc'))


def qemu():
    """qemu-ppc, the user-mode emulator the big-endian tests run in."""
    return shutil.which(os.environ.get('XI_QEMU_PPC', 'qemu-ppc'))
