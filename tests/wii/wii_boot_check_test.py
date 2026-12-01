"""Tests tools/wii_boot_check.py.

  python3 tests/wii/wii_boot_check_test.py

Synthetic run folders for each check, the previous-run wait (and a listener
gone), the exit code, --wait-loader on a loopback port, and the console lock
(default owners, pids, the stale-removal race).
"""

import io
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from contextlib import redirect_stdout

sys.path.insert(
    0,
    os.path.join(
        os.path.dirname(os.path.abspath(__file__)), '..', '..', 'tools'
    ),
)
import wii_boot_check as bc  # pylint: disable=wrong-import-position

ZONE = '[heap] zone-in: data 6.41 used 25.52 free; errors 1 (0x7d2 0)'
E7D3 = "[ps2] the game's error 0x7d3 (%d so far, 0 of them 0x7d2)"
LOAD = '[gx] 14.5 fps: 15 draws, 48 vertices a frame; not drawn as asked 1'
SCENE = '[gx] 58.7 fps: 580 draws, 1968 vertices a frame; not drawn as asked 3'
BEAT = ('[beat] %ds: %d frames (+%d); mmu 1/2 used; IOS: sdio/slot0 '
        'ioctlv 7 for %d ms (thread 1; 1 in flight, 5 calls)')


def run_check(d, run, *extra):
    buf = io.StringIO()
    with redirect_stdout(buf):
        rc = bc.main(['--dir', d, '--run', run, '--json'] + list(extra))
    return rc, {c['check']: c for c in json.loads(buf.getvalue())['checks']}


class Checks(unittest.TestCase):
    """Each check on a made-up run folder."""

    def setUp(self):
        self.d = tempfile.mkdtemp(prefix='wbc-')

    def tearDown(self):
        shutil.rmtree(self.d, ignore_errors=True)

    def make(self, name, lines, age=0):
        os.makedirs(os.path.join(self.d, name), exist_ok=True)
        p = os.path.join(self.d, name, 'log.txt')
        with open(p, 'w') as f:
            f.write('\n'.join(lines) + '\n')
        t = time.time() - age
        os.utime(p, (t, t))

    def test_good_run(self):
        self.make(
            'g',
            [
                BEAT % (5, 0, 0, 0),
                ZONE,
                E7D3 % 1,
                LOAD,
                SCENE,
                SCENE,
                BEAT % (10, 300, 300, 3),
            ],
        )
        rc, c = run_check(self.d, 'g')
        self.assertEqual(rc, 0, c)
        self.assertEqual(c['zone-in']['status'], 'ok')
        self.assertEqual(c['route']['status'], 'ok')

    def test_listener_never_started(self):
        rc, c = run_check(self.d, 'none')
        self.assertEqual(rc, 1)
        self.assertEqual(c['started']['status'], 'FAIL')
        self.assertIn('never started', c['started']['text'])

    def test_never_connected(self):
        os.makedirs(os.path.join(self.d, 'nc'))
        rc, c = run_check(self.d, 'nc')
        self.assertEqual(rc, 1)
        self.assertIn('never connected', c['started']['text'])

    def test_send_failed(self):
        self.make('s', [ZONE])
        rc, c = run_check(self.d, 's', '--send-rc', '1')
        self.assertEqual(rc, 1)
        self.assertEqual(c['send']['status'], 'FAIL')
        sl = os.path.join(self.d, 'send.txt')
        with open(sl, 'w') as f:
            f.write('12:00:00 s: not delivered: the program did not reach '
                    'the resident loader\n')
        rc, c = run_check(self.d, 's', '--send-rc', '0', '--send-log', sl)
        self.assertEqual(c['send']['status'], 'FAIL')
        with open(sl, 'w') as f:
            f.write('12:00:00 s: delivered\n')
        rc, c = run_check(self.d, 's', '--send-rc', '0', '--send-log', sl)
        self.assertEqual(c['send']['status'], 'ok')

    def test_no_zone_in(self):
        self.make('z', [BEAT % (5, 10, 10, 0)])
        rc, c = run_check(self.d, 'z')
        self.assertEqual(rc, 1)
        self.assertEqual(c['zone-in']['status'], 'FAIL')
        rc, c = run_check(self.d, 'z', '--zone-ins', '0')
        self.assertEqual(c['zone-in']['status'], 'ok')

    def test_broken_route(self):
        self.make('b', [ZONE, E7D3 % 1, LOAD, E7D3 % 2, LOAD, E7D3 % 3, LOAD])
        rc, c = run_check(self.d, 'b')
        self.assertEqual(rc, 1)
        self.assertEqual(c['route']['status'], 'FAIL')
        # A scene first, then the loading screen's count for good.
        self.make(
            'b4', [ZONE, SCENE, E7D3 % 1, E7D3 % 2, SCENE, LOAD, LOAD, LOAD]
        )
        rc, c = run_check(self.d, 'b4')
        self.assertEqual(c['route']['status'], 'FAIL')
        self.make('b5', [ZONE, E7D3 % 1, E7D3 % 2, LOAD, LOAD, SCENE])
        rc, c = run_check(self.d, 'b5')
        self.assertEqual(c['route']['status'], 'ok')
        # the loading screen alone, the error once: not the signature
        self.make('b2', [ZONE, E7D3 % 1, LOAD, LOAD])
        rc, c = run_check(self.d, 'b2')
        self.assertEqual(c['route']['status'], 'ok')
        # draws before the zone-in do not count
        self.make('b3', [LOAD, LOAD, E7D3 % 1, E7D3 % 2, ZONE, SCENE, SCENE])
        rc, c = run_check(self.d, 'b3')
        self.assertEqual(c['route']['status'], 'ok')

    def test_silent_beats_and_stalls(self):
        self.make('q', [ZONE, BEAT % (5, 10, 10, 0)], age=60)
        _, c = run_check(self.d, 'q')
        self.assertEqual(c['beats']['status'], 'FAIL')
        self.assertIn('has not grown', c['beats']['text'])
        # an ended run is not silent
        self.make('q2', [ZONE, BEAT % (5, 10, 10, 0), 'done: exit 0'], age=60)
        _, c = run_check(self.d, 'q2')
        self.assertEqual(c['beats']['status'], 'ok')
        self.make(
            'q3', [ZONE] + [BEAT % (5 * i, 100, 0, 0) for i in range(1, 14)]
        )
        _, c = run_check(self.d, 'q3')
        self.assertEqual(c['beats']['status'], 'FAIL')
        self.assertIn('13 beats in a row', c['beats']['text'])

    def test_long_ios_and_not_read_back(self):
        self.make(
            'i',
            [
                ZONE,
                BEAT % (5, 10, 10, 2500),
                '[gx] frame 1500 not read back (WL_ERR_NOMEM)',
            ],
        )
        rc, c = run_check(self.d, 'i')
        self.assertEqual(rc, 1)
        self.assertEqual(c['ios']['status'], 'FAIL')
        self.assertEqual(c['shots']['status'], 'FAIL')
        self.make('i2', [ZONE, BEAT % (5, 10, 10, 1999)])
        rc, c = run_check(self.d, 'i2')
        self.assertEqual(c['ios']['status'], 'ok')

    def test_require_cleaner(self):
        worked = ('[beat] 5s: 0 frames (+0); clean (512 ahead): 352 pages '
                  'cleaned in 11 batches')
        idle = ('[beat] 10s: 300 frames (+300); clean (512 ahead): 0 pages '
                'cleaned in 0 batches')
        gave_up = (
            '[mmu] the cleaner gave up: a write of 16 pages at slot 1256 '
            'took too long '
            '(2026 ms); no more writes ahead this run'
        )
        dead = ('[beat] 15s: 600 frames (+300); clean (512 ahead, GAVE UP: '
                'a write hung): 0 pages cleaned in 0 batches')
        cases = [
            ('active', [worked, idle], 'ok'),
            ('never cleaned', [idle], 'FAIL'),
            ('missing stats', [], 'FAIL'),
            ('gave up between beats', [worked, gave_up], 'FAIL'),
            ('give-up line missing', [worked, dead], 'FAIL'),
            (
                'disabled later',
                [worked, idle.replace('512 ahead', '0 ahead')],
                'FAIL',
            ),
        ]
        for name, lines, expected in cases:
            with self.subTest(name=name):
                self.make('c', [ZONE, SCENE] + lines + ['done: exit 0'])
                rc, checks = run_check(self.d, 'c', '--require-cleaner')
                self.assertEqual(checks['cleaner']['status'], expected)
                self.assertEqual(rc, int(expected == 'FAIL'))
                rc, checks = run_check(self.d, 'c')
                self.assertEqual(rc, 0, 'the cleaner check must remain opt-in')
                self.assertNotIn('cleaner', checks)

    def test_loader_early_return(self):
        srv = socket.socket()
        srv.bind(('127.0.0.1', 0))
        srv.listen(5)
        port = srv.getsockname()[1]
        try:
            self.make('l', [ZONE, BEAT % (5, 10, 10, 0)])
            hp = f'127.0.0.1:{port}'
            _, c = run_check(
                self.d,
                'l',
                '--loader',
                hp,
                '--limit',
                '600',
                '--since',
                str(time.time() - 88),
            )
            self.assertEqual(c['loader']['status'], 'FAIL')
            _, c = run_check(
                self.d,
                'l',
                '--loader',
                hp,
                '--limit',
                '600',
                '--since',
                str(time.time() - 590),
            )
            self.assertEqual(
                c['loader']['status'], 'ok'
            )  # (near the limit it is allowed back)
            self.make('l2', [ZONE, 'done: exit 0'])
            _, c = run_check(
                self.d,
                'l2',
                '--loader',
                hp,
                '--limit',
                '600',
                '--since',
                str(time.time() - 88),
            )
            self.assertEqual(c['loader']['status'], 'ok')  # (ended by itself)
        finally:
            srv.close()

    def test_fatal_exit_is_a_problem(self):
        # A fatal error ends `done: exit 3`: ended, but not ok. The loader
        # answering then is expected.
        srv = socket.socket()
        srv.bind(('127.0.0.1', 0))
        srv.listen(5)
        try:
            self.make(
                'f',
                [
                    ZONE,
                    BEAT % (5, 10, 10, 0),
                    '[mmu] fatal: no page for 0x12345678',
                    'done: exit 3',
                ],
            )
            rc, c = run_check(
                self.d,
                'f',
                '--loader',
                f'127.0.0.1:{srv.getsockname()[1]}',
                '--limit',
                '600',
                '--since',
                str(time.time() - 60),
            )
        finally:
            srv.close()
        self.assertEqual(rc, 1)
        self.assertEqual(c['exit']['status'], 'FAIL')
        self.assertIn('3', c['exit']['text'])
        self.assertIn('[mmu] fatal: no page', c['exit']['text'])
        self.make('f0', [ZONE, 'done: exit 0'])
        rc, c = run_check(self.d, 'f0')
        self.assertEqual(c['exit']['status'], 'ok')
        self.make('f1', [ZONE])
        rc, c = run_check(self.d, 'f1')
        self.assertEqual(c['exit']['status'], 'skip')

    def test_send_not_given_is_skip(self):
        self.make('s2', [ZONE])
        rc, c = run_check(self.d, 's2')
        self.assertEqual(c['send']['status'], 'skip')
        self.assertEqual(rc, 0)

    def test_loader_needs_since(self):
        srv = socket.socket()
        srv.bind(('127.0.0.1', 0))
        srv.listen(5)
        try:
            self.make('l3', [ZONE, BEAT % (5, 10, 10, 0)])
            _, c = run_check(
                self.d,
                'l3',
                '--loader',
                f'127.0.0.1:{srv.getsockname()[1]}',
                '--limit',
                '600',
            )
        finally:
            srv.close()
        self.assertEqual(c['loader']['status'], 'skip')

    def test_listener_could_not_listen(self):
        os.makedirs(os.path.join(self.d, 'pb'))
        with open(os.path.join(self.d, 'pb', 'result.json'), 'w') as f:
            json.dump(
                {
                    'status': 'error',
                    'reason':
                        'could not listen on port 7777: [Errno 98] in use',
                },
                f,
            )
        rc, c = run_check(self.d, 'pb')
        self.assertEqual(rc, 1)
        self.assertIn('could not listen', c['started']['text'])
        self.assertNotIn('never connected', c['started']['text'])

    def test_previous_listener_gone(self):
        os.makedirs(os.path.join(self.d, 'pg'))
        p = os.path.join(self.d, 'pg', 'result.json')
        with open(p, 'w') as f:
            json.dump({'status': 'running'}, f)
        old = time.time() - 120
        os.utime(p, (old, old))
        buf = io.StringIO()
        t0 = time.time()
        with redirect_stdout(buf):
            rc = bc.main(
                [
                    '--dir',
                    self.d,
                    '--prev-run',
                    'pg',
                    '--prev-wait',
                    '10',
                    '--json',
                ]
            )
        self.assertEqual(rc, 1)
        self.assertLess(
            time.time() - t0, 5, 'waited for a listener that is gone'
        )
        self.assertIn('not refreshed', buf.getvalue())

    def test_previous_result(self):
        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = bc.main(
                [
                    '--dir',
                    self.d,
                    '--prev-run',
                    'p',
                    '--prev-wait',
                    '0',
                    '--json',
                ]
            )
        self.assertEqual(rc, 1)
        os.makedirs(os.path.join(self.d, 'p'))
        with open(os.path.join(self.d, 'p', 'result.json'), 'w') as f:
            json.dump({'status': 'running'}, f)
        with redirect_stdout(io.StringIO()):
            self.assertEqual(
                bc.main(['--dir', self.d, '--prev-run', 'p', '--json']), 1
            )

        def later():
            time.sleep(1.2)
            with open(os.path.join(self.d, 'p', 'result.json'), 'w') as f:
                json.dump({'status': 'ok'}, f)

        t = threading.Thread(target=later)
        t.start()
        with redirect_stdout(io.StringIO()):
            self.assertEqual(
                bc.main(
                    [
                        '--dir',
                        self.d,
                        '--prev-run',
                        'p',
                        '--prev-wait',
                        '10',
                        '--json',
                    ]
                ),
                0,
            )
        t.join()


class Modes(unittest.TestCase):
    """--wait-loader and the console lock."""

    def setUp(self):
        self.d = tempfile.mkdtemp(prefix='wbc-')

    def tearDown(self):
        shutil.rmtree(self.d, ignore_errors=True)

    def call(self, *argv):
        with redirect_stdout(io.StringIO()):
            return bc.main(list(argv))

    def test_wait_loader(self):
        srv = socket.socket()
        srv.bind(('127.0.0.1', 0))
        srv.listen(5)
        port = srv.getsockname()[1]
        self.assertEqual(
            self.call(
                '--wait-loader', f'127.0.0.1:{port}', '--timeout', '5'
            ),
            0,
        )
        srv.close()
        t0 = time.time()
        self.assertEqual(
            self.call(
                '--wait-loader', f'127.0.0.1:{port}', '--timeout', '1.5'
            ),
            1,
        )
        self.assertLess(time.time() - t0, 8)

    def test_wait_loader_comes_up_late(self):
        s = socket.socket()
        s.bind(('127.0.0.1', 0))
        port = s.getsockname()[1]
        s.close()

        def later():
            time.sleep(1.5)
            srv = socket.socket()
            srv.bind(('127.0.0.1', port))
            srv.listen(5)
            time.sleep(4)
            srv.close()

        t = threading.Thread(target=later)
        t.start()
        self.assertEqual(
            self.call(
                '--wait-loader', f'127.0.0.1:{port}', '--timeout', '10'
            ),
            0,
        )
        t.join()

    def test_lock(self):
        lf = os.path.join(self.d, 'l.lock')
        self.assertEqual(
            self.call('--lock', '--lock-file', lf, '--owner', 'a'), 0
        )
        self.assertEqual(
            self.call('--lock', '--lock-file', lf, '--owner', 'b'), 1
        )
        self.assertEqual(
            self.call('--lock', '--lock-file', lf, '--owner', 'a'), 0
        )  # (its own)
        self.assertEqual(
            self.call('--unlock', '--lock-file', lf, '--owner', 'b'), 1
        )
        self.assertTrue(os.path.exists(lf))
        self.assertEqual(
            self.call('--touch-lock', '--lock-file', lf, '--owner', 'a'), 0
        )
        self.assertEqual(
            self.call('--unlock', '--lock-file', lf, '--owner', 'a'), 0
        )
        self.assertFalse(os.path.exists(lf))
        self.assertEqual(
            self.call('--lock', '--lock-file', lf, '--owner', 'b'), 0
        )
        self.assertEqual(
            self.call(
                '--unlock', '--lock-file', lf, '--owner', 'a', '--force'
            ),
            0,
        )
        self.assertFalse(os.path.exists(lf))

    def test_lock_stale_by_ttl_and_dead_pid(self):
        lf = os.path.join(self.d, 'l.lock')
        self.assertEqual(
            self.call('--lock', '--lock-file', lf, '--owner', 'a'), 0
        )
        old = time.time() - 5000
        os.utime(lf, (old, old))
        self.assertEqual(
            self.call('--lock', '--lock-file', lf, '--owner', 'b'), 0
        )  # a's is stale
        self.assertEqual(bc.lock_info(lf)['owner'], 'b')
        self.assertEqual(
            self.call('--unlock', '--lock-file', lf, '--owner', 'b'), 0
        )
        if os.name == 'posix':
            p = subprocess.Popen([sys.executable, '-c', 'pass'])
            p.wait()
            self.assertEqual(
                self.call(
                    '--lock',
                    '--lock-file',
                    lf,
                    '--owner',
                    'c',
                    '--lock-pid',
                    str(p.pid),
                ),
                0,
            )
            self.assertEqual(
                self.call('--lock', '--lock-file', lf, '--owner', 'd'), 0
            )  # c's script is gone
            self.assertEqual(bc.lock_info(lf)['owner'], 'd')

    def test_lock_default_owner_is_not_shared(self):
        # Two scripts that leave out --owner: the second must not get the
        # console.
        lf = os.path.join(self.d, 'l.lock')
        self.assertEqual(
            self.call('--lock', '--lock-file', lf, '--lock-pid', '1'), 0
        )
        self.assertEqual(
            self.call('--lock', '--lock-file', lf, '--lock-pid', '2'), 1
        )
        self.assertEqual(
            self.call('--lock', '--lock-file', lf, '--lock-pid', '1'), 0
        )  # (its own)
        self.assertEqual(
            self.call('--unlock', '--lock-file', lf, '--lock-pid', '2'), 1
        )
        self.assertEqual(
            self.call('--unlock', '--lock-file', lf, '--lock-pid', '1'), 0
        )
        self.assertFalse(os.path.exists(lf))

    def test_lock_same_owner_other_pid(self):
        lf = os.path.join(self.d, 'l.lock')
        self.assertEqual(
            self.call(
                '--lock',
                '--lock-file',
                lf,
                '--owner',
                'batch',
                '--lock-pid',
                '1',
            ),
            0,
        )
        self.assertEqual(
            self.call(
                '--lock',
                '--lock-file',
                lf,
                '--owner',
                'batch',
                '--lock-pid',
                '2',
            ),
            1,
        )
        self.assertEqual(
            self.call(
                '--lock',
                '--lock-file',
                lf,
                '--owner',
                'batch',
                '--lock-pid',
                '1',
            ),
            0,
        )

    def test_lock_stale_removal_race(self):
        # Another waiter judged the same lock stale, removed it and took a
        # fresh one between this waiter's look and its removal. This waiter
        # must not remove the fresh lock.
        lf = os.path.join(self.d, 'l.lock')
        self.assertEqual(
            self.call('--lock', '--lock-file', lf, '--owner', 'old'), 0
        )
        real = bc.lock_stale
        calls = {'n': 0}

        def stale(path, ttl):
            calls['n'] += 1
            if calls['n'] == 1:
                os.rename(
                    path, path + '.kept'
                )  # (kept: its inode is not reused)
                with open(path, 'w') as f:
                    json.dump(
                        {
                            'owner': 'fresh',
                            'host': 'h',
                            'pid': None,
                            'since': time.time(),
                        },
                        f,
                    )
                return True
            return real(path, ttl)

        bc.lock_stale = stale
        try:
            got = bc.acquire(lf, 'b', 0, 2700)
        finally:
            bc.lock_stale = real
        self.assertFalse(got)
        self.assertEqual(bc.lock_info(lf)['owner'], 'fresh')

    def test_lock_wait(self):
        lf = os.path.join(self.d, 'l.lock')
        self.assertEqual(
            self.call('--lock', '--lock-file', lf, '--owner', 'a'), 0
        )
        t0 = time.time()
        self.assertEqual(
            self.call(
                '--lock',
                '--lock-file',
                lf,
                '--owner',
                'b',
                '--lock-wait',
                '1.5',
            ),
            1,
        )
        self.assertGreaterEqual(time.time() - t0, 1.4)

    def test_default_lock_file_is_in_dir(self):
        self.assertEqual(
            self.call('--lock', '--dir', self.d, '--owner', 'a'), 0
        )
        self.assertTrue(os.path.exists(os.path.join(self.d, '.console.lock')))


if __name__ == '__main__':
    unittest.main()
