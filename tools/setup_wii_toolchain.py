#!/usr/bin/env python3
"""Installs the Wii port's toolchain as its lock pins it. No pacman, no sudo.

The lock is platforms/wii/toolchain/wii.lock.json.

  python3 tools/setup_wii_toolchain.py [--prefix DIR]
        devkitPPC r50 (GCC 16.1.0), libogc 3.1.0, libfat, elf2dol, wiiload
        and gdb into DIR (default ~/devkitpro-wii, which wii_toolchain.py
        finds without DEVKITPRO). They come from devkitPro's own Docker
        image, pinned by digest and read straight from the registry. Every
        layer is checked against its digest and every file against the
        lock's list before the install is moved into place. Run again, it
        checks the install and leaves it alone. Then it prints the
        environment lines, and the apt and pip lines for the rest.
  python3 tools/setup_wii_toolchain.py --packages DIR [--prefix DIR]
        the same from devkitPro's own .pkg.tar.zst archives in DIR (fetched
        in a browser from pkg.devkitpro.org, or a pacman cache), each
        checked against the lock's sha256.
  python3 tools/setup_wii_toolchain.py --apt [--apt-groups wii,be]
        [--apt-exact]
        also run the apt line (sudo apt-get install ...); without --apt it
        is only printed. --apt-exact: the lock's exact versions, from
        Ubuntu's snapshot.
  python3 tools/setup_wii_toolchain.py --pip
        also run the pip line for the modules that are not importable.
  python3 tools/setup_wii_toolchain.py --ghidra [DIR]
        also Ghidra and its Jython extension into DIR (default ~). Only
        tools/discover.py needs it, for a new game build.
  python3 tools/setup_wii_toolchain.py --skip-devkitpro ...
        only the other parts.
  python3 tools/setup_wii_toolchain.py --relock TAG
        rewrite the lock's devkitPro part and its file lists from
        devkitpro/devkitppc:TAG. The rest of the lock is kept.

Downloads are cached by digest in $XDG_CACHE_HOME/xi-toolchain (default
~/.cache/xi-toolchain; --cache). Linux on x86_64 or aarch64, WSL2 included.
Standard library only: Python 3.14 reads .pkg.tar.zst itself, older ones
need the zstd command for --packages.
"""

import argparse
import gzip
import hashlib
import io
import json
import os
import posixpath
import shutil
import subprocess
import sys
import tarfile
import time
import urllib.error
import urllib.request
import zipfile
from pathlib import Path

import wii_lock

ROOT = wii_lock.ROOT
TOOLCHAIN = 'platforms/wii/toolchain'
REGISTRY = 'https://registry-1.docker.io'
AUTH = ('https://auth.docker.io/token?service=registry.docker.io'
        '&scope=repository:{repo}:pull')
INDEX_TYPES = ', '.join((
    'application/vnd.oci.image.index.v1+json',
    'application/vnd.docker.distribution.manifest.list.v2+json',
    'application/vnd.oci.image.manifest.v1+json',
    'application/vnd.docker.distribution.manifest.v2+json',
))
DKP_IN_IMAGE = 'opt/devkitpro/'
IMAGE_ARCH = {'amd64': 'x86_64', 'arm64': 'aarch64'}
PKG_SERVER = {
    'dkp-libs': 'https://pkg.devkitpro.org/packages/{f}',
    'dkp-linux': 'https://pkg.devkitpro.org/packages/linux/{arch}/{f}',
}

# What the Wii build takes from devkitPro: (name, required, what for[, the
# only files of it the build uses]). --relock reads their versions from the
# image.
WII_PACKAGES = [
    ('devkitppc-gcc', True,
     'the compiler of every Wii object (build_wii.py; its full version is '
     'in the object key)'),
    ('devkitppc-binutils', True,
     'as, ld, ar, objcopy, nm, readelf, size: the links, codesize, the '
     'paged code region'),
    ('devkitppc-newlib', True, 'the C library (libc, libm) of every DOL'),
    ('devkitppc-crtls', True,
     "crt0 and rvl.ld / libogc_common.ld, the link scripts build_wii.py's "
     'tls_scripts() rewrites'),
    ('devkitppc-rules', False,
     "devkitPPC's make rules (wii_rules): not used by build_wii.py"),
    ('libogc', True, 'libogc, libwiiuse, libbte, libwiikeyboard, libaesnd, '
     'libasnd and their headers'),
    ('libfat-ogc', True,
     '-lfat (libdvm 2.1.0): platforms/wii/dvm_cache_fix.c patches its disc '
     'cache; dvm-test reads its dvm_cache.o'),
    ('gamecube-tools', True, 'elf2dol, which makes every DOL',
     ['tools/bin/elf2dol']),
    ('wiiload', False,
     'net-run (tools/wii_net_run.py): sends a DOL to the Homebrew Channel'),
    ('devkitPPC-gdb', False,
     "dolphin_run.py's --gdb: gdb against Dolphin's stub"),
    ('ppc-zlib', False, 'zlib for PowerPC: not linked by build_wii.py (the '
     'include path it adds is portlibs/ppc)'),
]


def log(*a):
    print(*a, flush=True)


def cache_dir(arg):
    if arg:
        return Path(arg).expanduser()
    base = os.environ.get('XDG_CACHE_HOME') or str(Path.home() / '.cache')
    return Path(base) / 'xi-toolchain'


# --- downloads ------------------------------------------------------------


def _download(r, out, expect, size, label, url):
    part = out.with_name(out.name + '.part')
    h, n, last = hashlib.sha256(), 0, 0.0
    total = size or int(r.headers.get('Content-Length') or 0)
    with open(part, 'wb') as f:
        while True:
            b = r.read(1 << 20)
            if not b:
                break
            f.write(b)
            h.update(b)
            n += len(b)
            if label and time.time() - last > 5:
                last = time.time()
                pct = f' ({100 * n // total}%)' if total else ''
                log(f'  {label}: {n / 1e6:.0f} MB{pct}')
    if expect and h.hexdigest() != expect:
        part.unlink()
        raise SystemExit(f'{url}: sha256 {h.hexdigest()}, the lock says '
                         f'{expect}')
    part.replace(out)
    return out


def http_get(url, headers=None, out=None, expect=None, size=None,
             label=None):
    """The body, or with out the file written.

    expect is its sha256 in hex, checked before the file is kept.
    """
    req = urllib.request.Request(
        url, headers=dict(headers or {}, **{'User-Agent':
                                            'xi-toolchain-setup'}))
    for attempt in range(4):
        try:
            with urllib.request.urlopen(req, timeout=120) as r:
                if out is None:
                    return r.read()
                return _download(r, out, expect, size, label, url)
        except urllib.error.HTTPError as e:
            if e.code in (401, 403, 404) or attempt == 3:
                raise SystemExit(f'{url}: HTTP {e.code} {e.reason}') from e
        except (urllib.error.URLError, TimeoutError, ConnectionError) as e:
            if attempt == 3:
                raise SystemExit(f'{url}: {e}') from e
        time.sleep(2 * (attempt + 1))
    return None


def cached(cache, digest, fetch, label):
    """cache/blobs/<digest>, fetched again by fetch(path) when it is bad."""
    algo, hexd = (digest.split(':', 1) if ':' in digest else
                  ('sha256', digest))
    p = cache / 'blobs' / f'{algo}-{hexd}'
    if p.exists():
        if wii_lock.sha256_file(p) == hexd:
            log(f'  {label}: cached')
            return p
        p.unlink()
    p.parent.mkdir(parents=True, exist_ok=True)
    fetch(p)
    return p


class Registry:
    """Docker Hub's registry API, anonymously, for one repository.

    The same pull `docker pull` makes, without Docker.
    """

    def __init__(self, repo):
        self.repo, self.tok = repo, None

    def headers(self, accept=None):
        if not self.tok:
            reply = http_get(AUTH.format(repo=self.repo))
            self.tok = json.loads(reply)['token']
        h = {'Authorization': 'Bearer ' + self.tok}
        if accept:
            h['Accept'] = accept
        return h

    def manifest(self, ref, digest=None):
        """(json, bytes, its digest); with digest, checked against it."""
        body = http_get(f'{REGISTRY}/v2/{self.repo}/manifests/{ref}',
                        self.headers(INDEX_TYPES))
        got = 'sha256:' + hashlib.sha256(body).hexdigest()
        if digest and got != digest:
            raise SystemExit(f'{self.repo}@{ref}: digest {got}, the lock '
                             f'says {digest}')
        return json.loads(body), body, got

    def blob(self, cache, digest, size=None, label=None):
        url = f'{REGISTRY}/v2/{self.repo}/blobs/{digest}'

        def fetch(p):
            http_get(url,
                     self.headers(),
                     out=p,
                     expect=digest.split(':', 1)[1],
                     size=size,
                     label=label)

        return cached(cache, digest, fetch, label or digest[:19])


# --- extraction -----------------------------------------------------------


def open_tar(path):
    """A tar stream for a layer (.tar.gz) or a package (.pkg.tar.zst/.xz)."""
    name = str(path)
    if name.endswith('.zst'):
        try:
            return tarfile.open(name, 'r|zst')
        except (tarfile.CompressionError, ValueError) as e:
            if not shutil.which('zstd'):
                raise SystemExit(f'{name}: this Python cannot read zstd and '
                                 'there is no zstd command') from e
            # pylint: disable-next=consider-using-with
            proc = subprocess.Popen(['zstd', '-dc', name],
                                    stdout=subprocess.PIPE)
            return tarfile.open(fileobj=proc.stdout, mode='r|')
    with open(path, 'rb') as f:
        magic = f.read(6)
    if magic[:2] == b'\x1f\x8b':
        return tarfile.open(name, 'r|gz')
    if magic == b'\xfd7zXZ\x00':
        return tarfile.open(name, 'r|xz')
    return tarfile.open(name, 'r|')


def rel_path(name, strip):
    name = name[2:] if name.startswith('./') else name
    name = name.lstrip('/')
    return name[len(strip):] if name.startswith(strip) else None


def remove(p):
    if p.is_symlink() or p.is_file():
        p.unlink()
    elif p.is_dir():
        shutil.rmtree(p)


def whiteout(rel, done, dest):
    """Applies an OCI whiteout entry. True when rel was one."""
    d, base = posixpath.split(rel)
    if base == '.wh..wh..opq':
        gone = [p for p in done if p.startswith(d + '/')]
    elif base.startswith('.wh.'):
        g = posixpath.join(d, base[4:])
        gone = [p for p in done if p == g or p.startswith(g + '/')]
    else:
        return False
    for p in gone:
        remove(dest / p)
        done.discard(p)
    return True


def write_checked(src, out, digest, name):
    h = hashlib.sha256()
    with open(out, 'wb') as f:
        while True:
            b = src.read(1 << 20)
            if not b:
                break
            f.write(b)
            h.update(b)
    if h.hexdigest() != digest:
        raise SystemExit(f'{name} has sha256 {h.hexdigest()}, the lock says '
                         f'{digest}')


def extract(archives, entries, dest, strip=DKP_IN_IMAGE):
    """The list's files from the archives into dest.

    A later archive's file replaces an earlier one's, as image layers do.
    Each regular file is checked against its sha256 as it is written.
    """
    want = {path: (digest, mode) for digest, mode, _, path in entries}
    done = set()
    for arc in archives:
        with open_tar(arc) as t:
            for m in t:
                rel = rel_path(m.name, strip)
                if rel is None or whiteout(rel, done, dest):
                    continue
                if rel not in want:
                    continue
                digest, mode = want[rel]
                out = dest / rel
                out.parent.mkdir(parents=True, exist_ok=True)
                if out.exists() or out.is_symlink():
                    remove(out)
                if m.issym():
                    os.symlink(m.linkname, out)
                elif m.islnk():
                    src = rel_path(m.linkname, strip)
                    if src not in done:
                        raise SystemExit(f'{arc}: {rel} is a hard link to '
                                         f'{m.linkname}, which is not in the '
                                         'lock')
                    try:
                        os.link(dest / src, out)
                    except OSError:
                        shutil.copy2(dest / src, out)
                elif m.isfile():
                    write_checked(t.extractfile(m), out, digest,
                                  f'{arc}: {rel}')
                    os.chmod(out, mode & 0o7777)
                else:
                    continue
                done.add(rel)
    missing = sorted(set(want) - done)
    if missing:
        raise SystemExit(f'{len(missing)} locked files were not in the '
                         f'archives, e.g. {missing[:5]}')


def verify(root, entries):
    res = wii_lock.check_tree(root, entries)
    bad = [(pkg, path, what) for pkg, r in res.items()
           for path, what in r['bad']]
    return res, bad


# --- the devkitPro install ------------------------------------------------


def stamp_for(lock, arch, source):
    plat = lock['devkitpro']['platforms'][arch]
    return {
        'release': lock['devkitpro']['release'],
        'arch': arch,
        'files_sha256': plat['files_sha256'],
        'source': source,
    }


def package_archives(a, lock, entries, arch):
    """The locked .pkg.tar.zst archives in --packages, checked."""
    archives = []
    for p in lock['devkitpro']['packages']:
        if not any(pkg == p['name'] for _, _, pkg, _ in entries):
            continue
        arc = p['archives'].get(arch) or p['archives'].get('any')
        name, url, want = arc['filename'], arc['url'], arc['sha256']
        f = Path(a.packages).expanduser() / name
        if not f.exists():
            raise SystemExit(f'{f}: missing ({url}, sha256 {want})')
        got = wii_lock.sha256_file(f)
        if got != want:
            raise SystemExit(f'{f}: sha256 {got}, the lock says {want}')
        log(f'  {name}: sha256 matches the lock')
        archives.append(f)
    return archives


def image_layers(lock, arch, cache):
    """The image's layers that hold the locked files, from the registry."""
    plat = lock['devkitpro']['platforms'][arch]
    img = lock['devkitpro']['image']
    reg = Registry(img['repository'])
    repo, tag, digest = img['repository'], img['tag'], img['index_digest']
    log(f'devkitPro: {repo}:{tag} ({digest[:19]}...) for {arch}, from the '
        'registry')
    index, _, _ = reg.manifest(img['index_digest'], img['index_digest'])
    man_digest = plat['manifest_digest']
    if not any(m['digest'] == man_digest for m in index.get('manifests', [])):
        raise SystemExit(f'the image index has no manifest {man_digest}')
    man, _, _ = reg.manifest(man_digest, man_digest)
    layer_digests = [layer['digest'] for layer in man['layers']]
    archives = []
    for layer in plat['layers']:
        if not layer['needed']:
            continue
        digest, size = layer['digest'], layer['size']
        if digest not in layer_digests:
            raise SystemExit(f'the image manifest has no layer {digest}')
        label = f'layer {digest[7:19]} ({size / 1e6:.0f} MB)'
        archives.append(reg.blob(cache, digest, size, label))
    return archives


def install_devkitpro(a, lock):
    arch = wii_lock.host_arch()
    if sys.platform != 'linux':
        raise SystemExit(
            'setup_wii_toolchain.py installs on Linux (WSL2 on Windows). On '
            "macOS: devkitPro's pacman with the lock's package versions, or "
            'Docker (platforms/wii/toolchain/Dockerfile, or build_wii.py '
            "with devkitPro's image)")
    entries = wii_lock.read_manifest(lock, arch)
    prefix = Path(a.prefix).expanduser().absolute()
    want = stamp_for(lock, arch, 'packages' if a.packages else 'image')
    stamp = prefix / wii_lock.STAMP
    have = json.loads(stamp.read_text()) if stamp.exists() else None

    if prefix.exists() and any(prefix.iterdir()):
        same = have and all(
            have.get(k) == want[k]
            for k in ('release', 'arch', 'files_sha256'))
        if same and not a.reinstall:
            release = have['release']
            log(f'devkitPro: {prefix} has the locked install ({release}); '
                'checking its files')
            _, bad = verify(prefix, entries)
            if not bad:
                log(f'devkitPro: all {len(entries)} locked files match: '
                    'nothing to do')
                return prefix
            log(f'devkitPro: {len(bad)} files differ from the lock (e.g. '
                f'{bad[0][1]}: {bad[0][2]}); installing again')
        elif not have and not a.force:
            raise SystemExit(f'{prefix} exists and was not made by this '
                             'script: give another --prefix, or --force to '
                             'replace it')

    if a.packages:
        archives = package_archives(a, lock, entries, arch)
    else:
        archives = image_layers(lock, arch, cache_dir(a.cache))

    stage = prefix.with_name(prefix.name + '.partial')
    if stage.exists():
        shutil.rmtree(stage)
    stage.mkdir(parents=True)
    log(f'devkitPro: extracting {len(entries)} files into {stage}')
    extract(archives, entries, stage)
    _, bad = verify(stage, entries)
    if bad:
        raise SystemExit(f'{len(bad)} files differ from the lock after '
                         f'extraction, e.g. {bad[:3]}')
    (stage / wii_lock.STAMP).write_text(json.dumps(want, indent=1) + '\n')
    if prefix.exists():
        old = prefix.with_name(prefix.name + '.old')
        if old.exists():
            shutil.rmtree(old)
        prefix.rename(old)
        stage.rename(prefix)
        shutil.rmtree(old)
    else:
        stage.rename(prefix)
    gcc = wii_lock.gcc_version(prefix)
    locked = lock['devkitpro']['versions']['gcc']
    if gcc != locked:
        raise SystemExit(f'{prefix}: powerpc-eabi-gcc says {gcc!r}, the lock '
                         f'{locked}')
    log(f'devkitPro: installed in {prefix} (powerpc-eabi-gcc {gcc}, libogc '
        f'{wii_lock.libogc_version(prefix)}); all files match the lock')
    return prefix


def print_env(prefix):
    log('\nAdd to your shell profile (~/.profile or ~/.bashrc):')
    log(f'  export DEVKITPRO={prefix}')
    log('  export DEVKITPPC=$DEVKITPRO/devkitPPC')
    if prefix == wii_lock.DEFAULT_PREFIX.absolute():
        log('(tools/wii_toolchain.py also finds ~/devkitpro-wii without them)')
    cur = os.environ.get('DEVKITPRO')
    if cur and Path(cur).absolute() != prefix:
        log(f'Note: DEVKITPRO is {cur} in this shell, and the build uses it '
            'first: change it to use this install')


# --- apt, pip, Ghidra -----------------------------------------------------


def sudo():
    return [] if hasattr(os, 'geteuid') and os.geteuid() == 0 else ['sudo']


def apt_line(lock, groups, exact=False):
    names = [
        p['name'] + ('=' + p['version'] if exact else '')
        for p in lock['apt']['packages']
        if p['group'] in groups
    ]
    return (sudo() + ['apt-get', 'install', '-y', '--no-install-recommends'] +
            (['--allow-downgrades'] if exact else []) + names)


def pip_line(lock, only_missing):
    pins = []
    for m in lock['python']['modules']:
        if not m.get('pip'):
            continue
        if (only_missing and
                wii_lock.py_module_version(m['module'], m['dist'])
                is not None):
            continue
        pins.append(m['pip'])
    return pins


def do_apt(a, lock):
    groups = a.apt_groups.split(',')
    unknown = set(groups) - {p['group'] for p in lock['apt']['packages']}
    if unknown:
        names = ', '.join(sorted(unknown))
        raise SystemExit(f'--apt-groups: no group {names} in the lock')
    snap = lock['apt']['snapshot']
    update = sudo() + ['apt-get', 'update'] + (['--snapshot', snap]
                                                if a.apt_exact else [])
    line = apt_line(lock, groups, exact=a.apt_exact)
    ubuntu = lock['apt']['ubuntu']
    names = ','.join(groups)
    log(f'\napt (Ubuntu {ubuntu}; groups {names}; the lock has '
        'the versions):')
    log('  ' + ' '.join(update) + ' && ' + ' '.join(line))
    if not a.apt_exact:
        log(f"  (--apt-exact: the locked versions, from Ubuntu's snapshot of "
            f'{snap})')
    if a.apt:
        subprocess.run(update, check=True)
        subprocess.run(line, check=True)


def externally_managed():
    if any((Path(p) / 'EXTERNALLY-MANAGED').exists()
           for p in (sys.prefix, sys.base_prefix)):
        return True
    return bool(
        list(Path(sys.base_prefix, 'lib').glob('python3*/EXTERNALLY-MANAGED')))


def do_pip(a, lock):
    pins = pip_line(lock, only_missing=False)
    log('\npip (only where the apt packages above are not available; the '
        'same versions):')
    log('  python3 -m pip install --user ' + ' '.join(pins))
    if not a.pip:
        return
    missing = pip_line(lock, only_missing=True)
    if not missing:
        log('pip: every module is importable already')
        return
    cmd = [sys.executable, '-m', 'pip', 'install', '--user'] + missing
    if externally_managed():
        cmd.append('--break-system-packages')
    subprocess.run(cmd, check=True)


def unzip(path, dest):
    with zipfile.ZipFile(path) as z:
        for i in z.infolist():
            out = (dest / i.filename).resolve()
            if not str(out).startswith(str(dest.resolve())):
                raise SystemExit(f'{path}: {i.filename} leaves the folder')
            if i.is_dir():
                out.mkdir(parents=True, exist_ok=True)
                continue
            out.parent.mkdir(parents=True, exist_ok=True)
            with z.open(i) as src, open(out, 'wb') as f:
                shutil.copyfileobj(src, f)
            mode = (i.external_attr >> 16) & 0o777
            if mode:
                os.chmod(out, mode)


def do_ghidra(a, lock):
    g = lock['ghidra']
    dest = Path(a.ghidra).expanduser().absolute()
    home = dest / g['folder']
    version, url = g['version'], g['url']
    if (wii_lock.ghidra_version(home) == version and
            (home / 'Ghidra/Extensions/Jython').is_dir()):
        log(f'Ghidra: {home} is {version} with Jython: nothing to do')
        return
    log(f'Ghidra {version}: {url}')

    def fetch(p):
        http_get(url,
                 out=p,
                 expect=g['sha256'],
                 size=g.get('size'),
                 label='ghidra')

    z = cached(cache_dir(a.cache), 'sha256:' + g['sha256'], fetch, 'ghidra')
    if not home.exists():
        log(f'Ghidra: unpacking into {dest}')
        unzip(z, dest)
    jy = home / g['jython']['zip']
    if not jy.exists():
        raise SystemExit(f'{jy}: missing from the Ghidra release')
    if wii_lock.sha256_file(jy) != g['jython']['sha256']:
        raise SystemExit(f'{jy}: sha256 differs from the lock')
    unzip(jy, home / 'Ghidra/Extensions')
    if dest == Path.home().absolute():
        where = 'tools/discover.py finds it there'
    else:
        where = f'export GHIDRA_INSTALL_DIR={home} for tools/discover.py'
    jdk, jdk_apt = g['jdk'], g['jdk_apt']
    log(f'Ghidra: {home} with Jython ({where}); it needs a JDK {jdk} (apt: '
        f'{jdk_apt})')


# --- --relock: the lock's devkitPro part from an image --------------------


def parse_desc(text):
    out, key = {}, None
    for line in text.splitlines():
        if line.startswith('%') and line.endswith('%'):
            key = line[1:-1]
            out[key] = []
        elif line and key:
            out[key].append(line)
    return out


def read_sync_db(raw, repo, sync):
    data = gzip.decompress(raw) if raw[:2] == b'\x1f\x8b' else raw
    with tarfile.open(fileobj=io.BytesIO(data)) as s:
        for e in s:
            if e.isfile() and e.name.endswith('/desc'):
                d = parse_desc(s.extractfile(e).read().decode())
                sync[d['NAME'][0]] = (repo, d)


def read_pacman(layers):
    """The image's pacman database.

    Returns (local: {name: (version, [paths under the root])},
    sync: {name: (repo, desc)}).
    """
    local_desc, local_files, sync = {}, {}, {}
    db = DKP_IN_IMAGE + 'pacman/var/lib/pacman/'
    for layer in layers:
        with open_tar(layer) as t:
            for m in t:
                n = m.name[2:] if m.name.startswith('./') else m.name
                if not n.startswith(db) or not m.isfile():
                    continue
                rest = n[len(db):]
                if rest.startswith('local/') and rest.count('/') == 2:
                    _, entry, fname = rest.split('/')
                    if fname in ('desc', 'files'):
                        data = t.extractfile(m).read().decode()
                        into = local_desc if fname == 'desc' else local_files
                        into[entry] = data
                elif rest.startswith('sync/') and rest.endswith('.db'):
                    read_sync_db(t.extractfile(m).read(), rest[5:-3], sync)
    local = {}
    for entry, text in local_desc.items():
        d = parse_desc(text)
        files = parse_desc(local_files.get(entry, '')).get('FILES', [])
        local[d['NAME'][0]] = (d['VERSION'][0], [
            f[len(DKP_IN_IMAGE):]
            for f in files
            if f.startswith(DKP_IN_IMAGE) and not f.endswith('/')
        ])
    return local, sync


def sha256_stream(f):
    h = hashlib.sha256()
    while True:
        b = f.read(1 << 20)
        if not b:
            return h.hexdigest()
        h.update(b)


def hash_layers(layers, wanted):
    """{path: (digest or '@target', mode, layer index)} for wanted paths.

    The last layer's copy wins, and whiteouts remove earlier ones.
    """
    out = {}
    for i, layer in enumerate(layers):
        with open_tar(layer) as t:
            for m in t:
                rel = rel_path(m.name, DKP_IN_IMAGE)
                if rel is None:
                    continue
                d, base = posixpath.split(rel)
                if base.startswith('.wh.'):
                    gone = (d if base == '.wh..wh..opq' else posixpath.join(
                        d, base[4:]))
                    for p in [
                            p for p in out
                            if p == gone or p.startswith(gone + '/')
                    ]:
                        del out[p]
                    continue
                if rel not in wanted:
                    continue
                if m.issym():
                    out[rel] = ('@' + m.linkname, 0o777, i)
                elif m.islnk():
                    src = rel_path(m.linkname, DKP_IN_IMAGE)
                    out[rel] = (out[src][0], m.mode & 0o7777, i)
                elif m.isfile():
                    out[rel] = (sha256_stream(t.extractfile(m)),
                                m.mode & 0o7777, i)
    return out


def relock_packages(local, sync, arch, packages):
    """Adds arch's versions and archives to packages; returns its files."""
    wanted, owner = set(), {}
    for name, required, needed_for, *needed_files in WII_PACKAGES:
        if name not in local:
            raise SystemExit(f'the image ({arch}) has no {name}')
        version, files = local[name]
        for f in files:
            wanted.add(f)
            owner[f] = name
        repo_name, desc = sync.get(name, (None, None))
        entry = packages.setdefault(
            name, {
                'name': name,
                'required': required,
                'needed_for': needed_for,
                'versions': {},
                'archives': {}
            })
        # A host program's build can differ between x86_64 and aarch64.
        entry['versions'][arch] = version
        if needed_files:
            entry['files_needed'] = needed_files[0]
        if desc and desc['VERSION'][0] == version:
            fn = desc['FILENAME'][0]
            key = 'any' if fn.endswith('-any.pkg.tar.zst') else arch
            entry['archives'][key] = {
                'filename': fn,
                'sha256': desc['SHA256SUM'][0],
                'size': int(desc['CSIZE'][0]),
                'url': PKG_SERVER[repo_name].format(f=fn, arch=arch)
            }
    return wanted, owner


def relock_platform(reg, cache, m, arch, tag, index_digest, packages,
                    versions):
    """Writes arch's file list; returns the lock's entry for arch."""
    repo = reg.repo
    man, _, _ = reg.manifest(m['digest'], m['digest'])
    layers = []
    for layer in man['layers']:
        digest, size = layer['digest'], layer['size']
        layers.append(
            reg.blob(cache, digest, size,
                     f'{arch} layer {digest[7:19]} ({size / 1e6:.0f} MB)'))
    local, sync = read_pacman(layers)
    wanted, owner = relock_packages(local, sync, arch, packages)
    if 'devkitPPC' in local:
        versions['devkitPPC'] = local['devkitPPC'][0]
    hashes = hash_layers(layers, wanted)
    lost = sorted(wanted - set(hashes))
    if lost:
        raise SystemExit(f'{arch}: {len(lost)} packaged files not found in '
                         f'the layers, e.g. {lost[:5]}')
    used = {i for _, _, i in hashes.values()}
    rel = f'{TOOLCHAIN}/devkitpro-wii.{arch}.files'
    lines = [
        f'# devkitPro files of the Wii build, from {repo}:{tag}@'
        f'{index_digest} ({arch}); written by tools/setup_wii_toolchain.py '
        '--relock',
        '# sha256 (or @symlink target)\tmode\tpackage\tpath under the '
        'devkitPro root'
    ]
    for path in sorted(hashes):
        dg, mode, _ = hashes[path]
        lines.append(f'{dg}\t{mode:04o}\t{owner[path]}\t{path}')
    (ROOT / rel).write_text('\n'.join(lines) + '\n')
    which = ', '.join(str(i + 1) for i in sorted(used))
    nlayers = len(man['layers'])
    log(f'{arch}: {len(hashes)} files in {len(WII_PACKAGES)} packages, from '
        f'layer(s) {which} of {nlayers}')
    return {
        'manifest_digest': m['digest'],
        'config_digest': man['config']['digest'],
        'layers': [{
            'digest': layer['digest'],
            'size': layer['size'],
            'needed': i in used
        } for i, layer in enumerate(man['layers'])],
        'files': rel,
        'files_sha256': wii_lock.sha256_file(ROOT / rel),
        'file_count': len(hashes)
    }


def relock(a, lock):
    repo = lock['devkitpro']['image']['repository']
    reg = Registry(repo)
    cache = cache_dir(a.cache)
    index, _, index_digest = reg.manifest(a.relock)
    log(f'{repo}:{a.relock} is {index_digest}')
    plats, packages, versions = {}, {}, {}
    for m in index['manifests']:
        p = m.get('platform', {})
        arch = IMAGE_ARCH.get(p.get('architecture'))
        if p.get('os') != 'linux' or not arch:
            continue
        plats[arch] = relock_platform(reg, cache, m, arch, a.relock,
                                      index_digest, packages, versions)
    if not plats:
        raise SystemExit(f'{repo}:{a.relock}: no linux/amd64 or linux/arm64 '
                         'image')
    pk = [packages[p[0]] for p in WII_PACKAGES]
    pv = {p['name']: next(iter(p['versions'].values())) for p in pk}
    versions.update({
        'gcc': pv['devkitppc-gcc'].rsplit('-', 1)[0],
        'libogc': pv['libogc'].rsplit('-', 1)[0]
    })
    dk = lock['devkitpro']
    dk['image'] = {
        'repository': repo,
        'tag': a.relock,
        'index_digest': index_digest
    }
    ppc = versions.get('devkitPPC', '?')
    gcc, ogc = versions['gcc'], versions['libogc']
    dk['release'] = f'devkitPPC {ppc}, GCC {gcc}, libogc {ogc}'
    dk['versions'] = versions
    dk['platforms'] = plats
    dk['packages'] = pk
    out = Path(a.lock)
    tmp = out.with_suffix('.tmp')
    tmp.write_text(json.dumps(lock, indent=2) + '\n')
    tmp.replace(out)
    release = dk['release']
    log(f'wrote {out}: {release}. Measure the port\'s sizes and '
        'speeds again before committing a new compiler.')


def main():
    ap = argparse.ArgumentParser(
        description=__doc__.split('\n\n', maxsplit=1)[0],
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=__doc__)
    ap.add_argument('--prefix',
                    default=str(wii_lock.DEFAULT_PREFIX),
                    help='where devkitPro goes (default %(default)s)')
    ap.add_argument('--packages',
                    metavar='DIR',
                    help="install from devkitPro's .pkg.tar.zst archives")
    ap.add_argument('--cache',
                    help='download cache (default '
                    '$XDG_CACHE_HOME/xi-toolchain)')
    ap.add_argument('--force',
                    action='store_true',
                    help='replace a --prefix this script did not make')
    ap.add_argument('--reinstall',
                    action='store_true',
                    help='install again even when the install matches')
    ap.add_argument('--skip-devkitpro',
                    action='store_true',
                    help='only the apt, pip and Ghidra parts')
    ap.add_argument('--apt',
                    action='store_true',
                    help='run the apt line (sudo) instead of only printing it')
    ap.add_argument('--apt-groups',
                    default='wii,be',
                    help='apt groups from the lock: wii, be, desktop, ghidra '
                    '(default %(default)s)')
    ap.add_argument('--apt-exact',
                    action='store_true',
                    help="the lock's exact versions, from Ubuntu's snapshot")
    ap.add_argument('--pip',
                    action='store_true',
                    help='run the pip line for the modules that are missing')
    ap.add_argument('--ghidra',
                    nargs='?',
                    const=str(Path.home()),
                    metavar='DIR',
                    help='also Ghidra and its Jython extension into DIR '
                    '(default ~)')
    ap.add_argument('--relock',
                    metavar='TAG',
                    help='rewrite the lock from devkitpro/devkitppc:TAG')
    ap.add_argument('--lock',
                    default=str(wii_lock.LOCK),
                    help=argparse.SUPPRESS)
    a = ap.parse_args()
    lock = wii_lock.load(a.lock)
    if a.relock:
        relock(a, lock)
        return
    prefix = None
    if not a.skip_devkitpro:
        prefix = install_devkitpro(a, lock)
    do_apt(a, lock)
    do_pip(a, lock)
    if a.ghidra:
        do_ghidra(a, lock)
    if prefix:
        print_env(prefix)
    log('\nThen: python3 tools/build_wii.py toolchain-check')


if __name__ == '__main__':
    main()
