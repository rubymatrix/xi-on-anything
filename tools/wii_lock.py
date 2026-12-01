"""The Wii toolchain's lock: wii.lock.json and the file lists beside it.

They live in platforms/wii/toolchain. setup_wii_toolchain.py installs what
the lock pins, and `build_wii.py toolchain-check` compares an install with
it. The devkitPro part is pinned file by file: every file the Wii build can
use from devkitPPC and libogc is in devkitpro-wii.<arch>.files with its
sha256, mode and package, one a line:

  <sha256 or @symlink target> TAB <mode> TAB <package> TAB <path>

The path is under the devkitPro root. The lock holds the list's own sha256.
Standard library only, so the Docker image can run it before anything else
is installed.
"""

import hashlib
import importlib.metadata
import importlib.util
import json
import os
import platform
import re
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LOCK = ROOT / 'platforms/wii/toolchain/wii.lock.json'
# setup_wii_toolchain.py's prefix, which wii_toolchain.py also tries.
DEFAULT_PREFIX = Path.home() / 'devkitpro-wii'
# Written into an install made by setup_wii_toolchain.py.
STAMP = '.xi-toolchain.json'


def load(path=LOCK):
    return json.loads(Path(path).read_text())


def host_arch():
    m = platform.machine().lower()
    return {'amd64': 'x86_64', 'x64': 'x86_64', 'arm64': 'aarch64'}.get(m, m)


def sha256_file(path, chunk=1 << 20):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        while True:
            b = f.read(chunk)
            if not b:
                return h.hexdigest()
            h.update(b)


def manifest_path(lock, arch):
    ent = lock['devkitpro']['platforms'].get(arch)
    return (ROOT / ent['files']) if ent else None


def read_manifest(lock, arch):
    """[(digest or '@target', mode, package, path)] from the file list.

    The list is checked against the lock's sha256 for it first.
    """
    ent = lock['devkitpro']['platforms'].get(arch)
    if not ent:
        pinned = ', '.join(lock['devkitpro']['platforms'])
        raise SystemExit(f'the lock pins devkitPro for {pinned}, not {arch}')
    p = ROOT / ent['files']
    got, want = sha256_file(p), ent['files_sha256']
    if got != want:
        raise SystemExit(f'{p}: sha256 {got}, the lock says {want} (edited '
                         'by hand? setup_wii_toolchain.py --relock writes '
                         'both)')
    out = []
    for line in p.read_text().splitlines():
        if not line or line.startswith('#'):
            continue
        digest, mode, pkg, path = line.split('\t')
        out.append((digest, int(mode, 8), pkg, path))
    return out


def check_entry(root, digest, mode, path):
    """None when root/path is the locked file, else what is wrong."""
    p = Path(root) / path
    if digest.startswith('@'):
        if not p.is_symlink():
            return 'missing' if not p.exists() else 'not a symlink'
        t = os.readlink(p)
        if t == digest[1:]:
            return None
        return f'symlink to {t}, locked {digest[1:]}'
    if not p.exists() or p.is_dir():
        return 'missing'
    if sha256_file(p) != digest:
        return 'differs'
    if (mode & 0o111) and not os.access(p, os.X_OK):
        return 'not executable'
    return None


def check_tree(root, entries):
    """{package: {'files': n, 'bad': [(path, what)]}} for entries."""
    res = {}
    for digest, mode, pkg, path in entries:
        r = res.setdefault(pkg, {'files': 0, 'bad': []})
        r['files'] += 1
        what = check_entry(root, digest, mode, path)
        if what:
            r['bad'].append((path, what))
    return res


# --- what is installed, for toolchain-check's report ----------------------


def run_out(args):
    try:
        r = subprocess.run(args,
                           capture_output=True,
                           text=True,
                           timeout=60,
                           check=False)
    except (OSError, subprocess.TimeoutExpired):
        return None
    return (r.stdout or r.stderr).strip() if r.returncode == 0 else None


def gcc_version(root):
    gcc = Path(root) / 'devkitPPC/bin/powerpc-eabi-gcc'
    return run_out([str(gcc), '-dumpfullversion'])


def libogc_version(root):
    p = Path(root) / 'libogc/include/ogc/libversion.h'
    if not p.exists():
        return None
    m = re.search(r"_V_STRING\s+\"libOGC Release 'v?([^']+)'",
                  p.read_text(errors='replace'))
    return m.group(1) if m else None


def dpkg_version(name):
    if not shutil.which('dpkg-query'):
        return None
    out = run_out(
        ['dpkg-query', '-W', '-f', '${db:Status-Status} ${Version}', name])
    if not out or not out.startswith('installed'):
        return None
    return out.split(' ', 1)[1] if ' ' in out else ''


def py_module_version(module, dist):
    if importlib.util.find_spec(module) is None:
        return None
    try:
        return importlib.metadata.version(dist)
    except importlib.metadata.PackageNotFoundError:
        return '(installed, version unknown)'


def ghidra_install():
    env = os.environ.get('GHIDRA_INSTALL_DIR')
    if env and Path(env).is_dir():
        return Path(env)
    found = sorted(Path.home().glob('ghidra*_PUBLIC'), reverse=True)
    return found[0] if found else None


def ghidra_version(d):
    p = Path(d) / 'Ghidra/application.properties'
    if not p.exists():
        return None
    m = re.search(r'^application\.version=(.+)$',
                  p.read_text(errors='replace'), re.M)
    return m.group(1).strip() if m else None
