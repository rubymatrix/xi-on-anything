"""tools/lint.py's tool lookup and its reading of findings, on this host.

On Windows the pinned tools are build/lint/venv/Scripts/<name>.exe, and the
tools print a nested file's path with either separator: a finding must still
land on the changed lines, which git names with '/'. With core.autocrlf, the
checkout has CRLF line ends that git does not commit: checkpatch must not
report them.

  python tests/tools/lint_test.py [-v]
"""
import os
import shutil
import sys
import tempfile
import unittest
from unittest import mock

TOOLS = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__)))), 'tools')
sys.path.insert(0, TOOLS)
import lint  # noqa: E402  pylint: disable=wrong-import-position


class ToolPath(unittest.TestCase):
    """tool_path finds the pinned tool in build/lint's venv."""

    def test_pinned_tool(self):
        with tempfile.TemporaryDirectory() as venv:
            bindir = os.path.join(venv, 'Scripts' if os.name == 'nt' else 'bin')
            os.makedirs(bindir)
            suffix = '.exe' if os.name == 'nt' else ''
            exe = os.path.join(bindir, 'clang-format' + suffix)
            with open(exe, 'w', encoding='utf-8'):
                pass
            os.chmod(exe, 0o755)
            with mock.patch.object(lint, 'VENV_DIR', venv):
                found = lint.tool_path('clang-format')
            self.assertEqual(os.path.normcase(found or ''),
                             os.path.normcase(exe))


class Parse(unittest.TestCase):
    """parse keeps a nested file's finding on a checked line."""

    def test_nested_file(self):
        keep = {'host/addons/core.c': {12}}
        for path in ('host/addons/core.c',
                     os.path.join('host', 'addons', 'core.c')):
            out = (f'{path}:12: WARNING:LINE_SPACING: Missing a blank line\n'
                   f'{path}:13: a line not checked\n')
            found = lint.parse('checkpatch', out, keep)
            self.assertEqual([(f.path, f.line) for f in found],
                             [('host/addons/core.c', 12)], path)


class Scope(unittest.TestCase):
    """A folder named on the command line takes the files git names in it."""

    def test_nested_prefix(self):
        folder = os.path.join(lint.ROOT, 'host', 'addons')
        prefixes = lint.scope_prefixes([folder])
        self.assertTrue(lint.in_scope('host/addons/core.c', prefixes))
        self.assertFalse(lint.in_scope('host/frame.c', prefixes))


@unittest.skipUnless(
    os.path.exists(os.path.join(lint.CHECKPATCH_DIR, 'checkpatch.pl'))
    and shutil.which('perl'), 'needs tools/lint.py --setup and perl')
class LineEnds(unittest.TestCase):
    """CRLF line ends are a finding only where git commits them."""

    def crlf_findings(self, autocrlf):
        env = {'GIT_CONFIG_COUNT': '1', 'GIT_CONFIG_KEY_0': 'core.autocrlf',
               'GIT_CONFIG_VALUE_0': autocrlf}
        with tempfile.TemporaryDirectory(dir=lint.TOOLS_DIR) as tmp:
            path = os.path.join(tmp, 'crlf.c')
            with open(path, 'wb') as f:
                f.write(b'/*\r\n * A comment.\r\n */\r\nint x;\r\n')
            rel = os.path.relpath(path, lint.ROOT).replace(os.sep, '/')
            with mock.patch.dict(os.environ, env):
                found = lint.run_checkpatch({rel: None})
        return sorted(f.line for f in found
                      if 'DOS_LINE_ENDINGS' in f.message
                      or 'TRAILING_WHITESPACE' in f.message)

    def test_autocrlf(self):
        self.assertEqual(self.crlf_findings('true'), [])
        self.assertEqual(self.crlf_findings('false'), [1, 2, 3, 4])


if __name__ == '__main__':
    unittest.main()
