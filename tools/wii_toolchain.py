"""Paths shared by the Nintendo Wii tools (build_wii.py).

The Wii needs devkitPPC and libogc from devkitPro. DEVKITPRO names its root;
else /opt/devkitpro is tried. Without either, build_wii.py runs itself in
devkitPro's Docker image, pinned below, so a Mac or a Linux box needs only
Docker.

XI_WII_BUILD_DIR is the output (default build/wii).
"""

import os
import shutil
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
EXE = '.exe' if sys.platform == 'win32' else ''
OUT = Path(os.environ.get('XI_WII_BUILD_DIR',
                          str(ROOT / 'build/wii'))).resolve()

# devkitPPC r50 (GCC 16.1.0) and libogc 3.1.0, the versions the port was
# measured with.
IMAGE = ('devkitpro/devkitppc@sha256:'
         '44cb1a920e1ec3ec7c06767493c3b85f8d643d6137cc4661f0201895ac6e4967')


def devkitpro():
    """devkitPro's root with devkitPPC and libogc in it, or None."""
    for c in (os.environ.get('DEVKITPRO'), '/opt/devkitpro'):
        if not c:
            continue
        p = Path(c)
        if ((p / 'devkitPPC/bin' / ('powerpc-eabi-gcc' + EXE)).exists()
                and (p / 'libogc/lib/wii/libogc.a').exists()):
            return p.resolve()
    return None


DKP = devkitpro()
PPC = DKP / 'devkitPPC/bin' if DKP else None
LIBOGC = DKP / 'libogc' if DKP else None
PORTLIBS = DKP / 'portlibs/ppc' if DKP else None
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
            'devkitPPC and libogc not found. Install them with devkitPro\'s '
            'pacman (`pacman -S wii-dev`) and set DEVKITPRO, or install '
            'Docker and build_wii.py uses devkitPro\'s image.')
