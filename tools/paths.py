"""Where the tools keep things.

In the checkout:
  build/       compiled output
  generated/   files made from the game (unpacked DLLs, translated C)
  logs/        tool logs and replay runs

Outside it, in the root the game and the launcher share (host/prefpath.h):
  <data>/FFXI/        the game's own files (signin.cfg, saved.reg, addons)
  <tools>/<name>/     toolchains: LLVM, CPython, the Android SDK and
                      emulator. They take hours to build and outlive a
                      clean checkout. XI_TOOLCHAINS moves them.

  python3 tools/paths.py data|game-data|toolchains|logs   prints one
"""

import os
import shutil
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ORG = 'xi-on-anything'
OLD_ORG = 'FFXIRecompile'
LOGS = os.path.join(ROOT, 'logs')


def _base(local=False):
    """The folder the per-user root sits in.

    On Windows the game's files roam (%APPDATA%, as SDL_GetPrefPath) and
    toolchains do not (local=True: %LOCALAPPDATA%, as the launcher).
    """
    if sys.platform == 'darwin':
        return os.path.expanduser('~/Library/Application Support')
    if os.name == 'nt':
        return os.environ.get('LOCALAPPDATA' if local else 'APPDATA', '')
    return os.environ.get('XDG_DATA_HOME') or os.path.expanduser(
        '~/.local/share')


def migrate(base):
    """Renames <base>/FFXIRecompile to <base>/xi-on-anything once.

    Same rule as the game's pref_migrate: only when the new root is
    missing or holds nothing but empty folders.
    """
    old, new = os.path.join(base, OLD_ORG), os.path.join(base, ORG)
    if not os.path.isdir(old):
        return
    if os.path.isdir(new):
        for top, dirs, files in os.walk(new, topdown=False):
            if files:
                return
            for d in dirs:
                os.rmdir(os.path.join(top, d))
        os.rmdir(new)
    os.rename(old, new)
    print(f'moved {old} to {new}', file=sys.stderr)


def data_root(local=False):
    """The shared per-user root, moved from its old name if need be."""
    base = _base(local)
    migrate(base)
    return os.path.join(base, ORG)


def game_data():
    """The game's own files: FFXI_DATA_DIR, else <data>/FFXI."""
    return os.environ.get('FFXI_DATA_DIR') or os.path.join(data_root(), 'FFXI')


def toolchains():
    """XI_TOOLCHAINS, else <data>/toolchains."""
    return os.environ.get('XI_TOOLCHAINS') or os.path.join(
        data_root(local=True), 'toolchains')


def toolchain(name):
    """<toolchains>/<name>, moved there from build/<name> the first time."""
    path = os.path.join(toolchains(), name)
    old = os.path.join(ROOT, 'build', name)
    if not os.path.exists(path) and os.path.isdir(old):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        shutil.move(old, path)
        _after_move(path, old)
        print(f'moved {old} to {path}', file=sys.stderr)
    return path


def _after_move(path, old):
    """Fixes what names the old folder by absolute path.

    CMake refuses a build folder that moved, so its cache goes and the next
    build configures again. An emulator's .ini files are rewritten.
    """
    for top, _, files in os.walk(path):
        for f in files:
            p = os.path.join(top, f)
            if f == 'CMakeCache.txt':
                os.remove(p)
                continue
            in_avd = os.sep + 'avd' + os.sep in p[len(path):]
            if not (in_avd and f.endswith('.ini')):
                continue
            with open(p, encoding='utf-8', errors='surrogateescape') as fh:
                text = fh.read()
            if old in text:
                with open(p, 'w', encoding='utf-8',
                          errors='surrogateescape') as fh:
                    fh.write(text.replace(old, path))


def log(name):
    """logs/<name>, its folder made."""
    os.makedirs(LOGS, exist_ok=True)
    return os.path.join(LOGS, name)


if __name__ == '__main__':
    what = {
        'data': data_root,
        'game-data': game_data,
        'toolchains': toolchains,
        'logs': lambda: LOGS,
    }
    if len(sys.argv) == 3 and sys.argv[1] == 'toolchain':
        print(toolchain(sys.argv[2]))
    elif len(sys.argv) == 2 and sys.argv[1] in what:
        print(what[sys.argv[1]]())
    else:
        sys.exit('usage: paths.py data|game-data|toolchains|logs'
                 '|toolchain <name>')
