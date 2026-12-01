"""Tests compile_stale in tools/build.py (cl) and tools/build_posix.py.

An object must be compiled again when a header its source includes changes,
not only when its source does. Without that, an incremental build kept an
object compiled against gfx.h's older GfxDraw (51d7a99): the overlay's draws
reached the back end with the fields moved, and no addon drew.

Compiles in a temporary folder: cl on Windows with Visual Studio, the host's
compiler (clang or GCC) elsewhere.

  python tests/tools/build_stale_test.py [-v]
"""
import os
import sys
import tempfile
import time
import unittest
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))), 'tools'))
import build  # noqa: E402

# a.h's folder takes every escape a depfile has (GCC and clang write "\ ", "\#" and "$$"): a path read without
# them is missing, and its object compiled every time
A_H = os.path.join('w #1 $x', 'a.h')
SOURCES = {
    A_H: '#define A 1\n',
    'b.h': '#include "w #1 $x/a.h"\n',  # a.h reaches one.c through b.h
    'one.c': '#include "b.h"\nint one(void) { return A; }\n',
    'two.c': 'int two(void) { return 2; }\n',
}
OBJDIR = os.path.join('build', 'stale')


class Stale:
    """The checks, for a driver: its module (whose ROOT is patched), its object suffix, the name of the list of
    headers it keeps for a source, and a build of one.c and two.c."""
    module, obj, deps = None, None, None

    def build(self):
        raise NotImplementedError

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = self.tmp.name
        for name, text in SOURCES.items():
            os.makedirs(os.path.dirname(os.path.join(self.root, name)), exist_ok=True)
            with open(os.path.join(self.root, name), 'w') as f:
                f.write(text)
        for module in {build, self.module}:
            patch = mock.patch.object(module, 'ROOT', self.root)
            patch.start()
            self.addCleanup(patch.stop)
        self.addCleanup(self.tmp.cleanup)
        self.build()
        # everything built a minute ago from sources two minutes old
        self.now = time.time()
        for name in SOURCES:
            self.age(name, 120)
        for name in ('one', 'two'):
            self.age(os.path.join(OBJDIR, name + self.obj), 60)

    def age(self, name, seconds):
        t = self.now - seconds
        os.utime(os.path.join(self.root, name), (t, t))

    def rebuilt(self):
        """Builds again; the objects compiled this time."""
        self.build()
        return sorted(n for n in ('one', 'two')
                      if os.path.getmtime(os.path.join(self.root, OBJDIR, n + self.obj)) > self.now - 30)

    def test_up_to_date(self):
        self.assertEqual(self.rebuilt(), [])

    def test_source_changed(self):
        self.age('two.c', 30)
        self.assertEqual(self.rebuilt(), ['two'])

    def test_included_header_changed(self):
        self.age(A_H, 30)
        self.assertEqual(self.rebuilt(), ['one'])

    def test_no_dependency_list(self):
        """An object an older build made has no list of its headers: it cannot be shown current."""
        os.remove(os.path.join(self.root, OBJDIR, self.deps('two')))
        self.assertEqual(self.rebuilt(), ['two'])


@unittest.skipUnless(sys.platform == 'win32', 'cl: Windows only')
class MsvcStale(Stale, unittest.TestCase):
    module, obj = build, '.obj'

    @staticmethod
    def deps(name):
        return name + '.c.json'  # cl /sourceDependencies

    @classmethod
    def setUpClass(cls):
        cls.env = build.msvc_env('x64')

    def build(self):
        build.compile_stale(self.env, ['one.c', 'two.c'], OBJDIR, [])


@unittest.skipIf(sys.platform == 'win32', 'build_posix.py: macOS and Linux')
class PosixStale(Stale, unittest.TestCase):
    obj = '.o'

    @staticmethod
    def deps(name):
        return name + '.d'  # -MMD -MF

    @classmethod
    def setUpClass(cls):
        import build_posix
        cls.module = build_posix

    def build(self):
        self.module.compile_stale(['one.c', 'two.c'], OBJDIR, [])


if __name__ == '__main__':
    unittest.main()
