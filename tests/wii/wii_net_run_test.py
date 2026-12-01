"""Tests tools/wii_net_run.py.

  python3 tests/wii/wii_net_run_test.py

Synthetic game streams over loopback sockets, in listen mode with --no-load,
so nothing leaves this machine. Covers:
  * how the connection closed (fin, reset, replaced);
  * a reconnect: the same run's, the game's cleaned name, and another run's
    refused;
  * a prefix of a record, then the whole record (resent, not bad), with
    prefixes shorter than the header too;
  * a record cut by the connection and sent again;
  * a run with no END but the game's exit line (0 ok, not 0 failed), and the
    exit grace;
  * a port already held, and result.json held by a reader (Windows);
  * the shots asked, written, not read back and unreached, and stalls;
  * the provisional result.json and its refresh, and --rebuild-result.
"""

import json
import os
from pathlib import Path
import shutil
import socket
import struct
import sys
import tempfile
import threading
import time
import unittest
import zlib
from unittest.mock import patch

sys.path.insert(
    0,
    os.path.join(
        os.path.dirname(os.path.abspath(__file__)), '..', '..', 'tools'
    ),
)
import wii_net_run  # pylint: disable=wrong-import-position


def record(off, text):
    payload = text.encode()
    return (
        b'\x02R%08x %04x %08x\n'
        % (off, len(payload), zlib.crc32(payload) & 0xFFFFFFFF)
        + payload
    )


def card_block(offset, payload):
    return (
        b'\x02R%08x %04x %08x\n' % (offset, len(payload), zlib.crc32(payload))
        + payload
    )


class Game:
    """The program's side: connects to the listener and sends HELLO and
    records. Lines become records at the right offsets across
    connections."""

    def __init__(self, port, name):
        self.port, self.name, self.off = port, name, 0

    def connect(self, name=None, timeout=10):
        end = time.time() + timeout
        while True:
            try:
                s = socket.create_connection(
                    ('127.0.0.1', self.port), timeout=2
                )
                break
            except OSError:
                if time.time() > end:
                    raise
                time.sleep(0.05)
        s.sendall(b'HELLO WLNET2 %s\n' % (name or self.name).encode())
        return s

    def rec(self, text):
        r = record(self.off, text)
        self.off += len(text.encode())
        return r

    def lines(self, lines):
        return b''.join(self.rec(l + '\n') for l in lines)


def free_port():
    s = socket.socket()
    s.bind(('127.0.0.1', 0))
    p = s.getsockname()[1]
    s.close()
    return p


def reset_close(s):
    s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
    s.close()


class Harness(unittest.TestCase):
    """A listener per test, in a scratch folder."""

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix='wnr-')
        self.port = free_port()
        self.thread = None
        self.rc = None

    def tearDown(self):
        if self.thread:
            self.thread.join(60)
        shutil.rmtree(self.tmp, ignore_errors=True)

    def start(self, name, *extra):
        argv = [
            '--wii',
            '127.0.0.1',
            '--no-load',
            '--dol',
            'x.dol',
            '--name',
            name,
            '--mode',
            'listen',
            '--pc-ip',
            '127.0.0.1',
            '--listen-addr',
            '127.0.0.1',
            '--port',
            str(self.port),
            '--out',
            self.tmp,
            '--idle',
            '3',
            '--quit-wait',
            '2',
            '--connect-timeout',
            '10',
        ] + list(extra)

        def go():
            self.rc = wii_net_run.main(argv)

        self.thread = threading.Thread(target=go)
        self.thread.start()
        self.run_dir = os.path.join(self.tmp, name)
        return Game(self.port, name)

    def result(self):
        self.thread.join(60)
        self.assertFalse(self.thread.is_alive(), 'the listener did not finish')
        with open(os.path.join(self.run_dir, 'result.json')) as f:
            return json.load(f)

    def log(self):
        with open(os.path.join(self.run_dir, 'log.txt')) as f:
            return f.read()


class CardLog(unittest.TestCase):
    """The card log: armed, read back and merged."""

    def recover(
        self,
        interrupted=False,
        marker_key=None,
        footer=b'[card log] exit 0, dropped 0\n',
    ):
        with tempfile.TemporaryDirectory() as folder, socket.socket() as server:
            server.bind(('127.0.0.1', 0))
            server.listen()
            server.settimeout(6)
            port = server.getsockname()[1]
            key = (
                wii_net_run.arm_card_log(folder)
                .partition('=')[2]
                .encode('ascii')
            )
            body = b'[beat] 90s: 750 frames\ndone: exit 0\n' + footer
            wire = b'[card log] start ' + (marker_key or key) + b'\n' + body
            head = b'LOG3 %d %08x\n' % (len(wire), zlib.crc32(wire))
            if interrupted:
                first = card_block(0, wire[:16])
                block = card_block(16, wire[16:])
                responses = [
                    (0, first[:30] + first + first + block[:-1]),
                    (16, block),
                ]
            else:
                responses = [(0, card_block(0, wire))]
            requests = []

            def serve():
                for _, response in responses:
                    with server.accept()[0] as client, client.makefile(
                        'rb'
                    ) as request:
                        requests.append(
                            request.readline(64) + request.readline(16)
                        )
                        client.sendall(head + response)

            worker = threading.Thread(target=serve)
            worker.start()
            result = wii_net_run.recover_card_log('127.0.0.1', port, folder, 5)
            worker.join(7)
            self.assertFalse(worker.is_alive())
            self.assertEqual(
                requests,
                [key + b'\n%08x\n' % offset for offset, _ in responses],
            )
            output = Path(folder) / 'card.log'
            return (
                result,
                output.read_bytes() if output.exists() else None,
                body,
            )

    def test_card_log_retries_short_transfer_without_mixing_connections(self):
        result, log, body = self.recover(interrupted=True)
        self.assertEqual(result['status'], 'complete')
        self.assertEqual(result['exit_code'], 0)
        self.assertEqual(log, body)
        self.assertEqual(result['bytes'], len(log))

    def test_card_log_rejects_stale_run(self):
        result, log, _ = self.recover(marker_key=b'0' * 32)
        self.assertEqual(result['status'], 'wrong-run')
        self.assertIsNone(log)

    def test_card_log_retains_incomplete_run_without_certifying_it(self):
        result, log, body = self.recover(footer=b'')
        self.assertEqual(result['status'], 'incomplete')
        self.assertIsNone(result['exit_code'])
        self.assertEqual(log, body)

    def test_card_log_counts_local_drops(self):
        result, _, _ = self.recover(footer=b'[card log] exit 0, dropped 2\n')
        self.assertEqual(result['status'], 'incomplete')
        self.assertEqual(result['dropped'], 2)

    def test_card_log_saves_verified_prefix_across_invocations(self):
        with tempfile.TemporaryDirectory() as folder, socket.socket() as server:
            key = (
                wii_net_run.arm_card_log(folder)
                .partition('=')[2]
                .encode('ascii')
            )
            body = (
                b'fixture data\n' * 16
                + b'done: exit 0\n[card log] exit 0, dropped 0\n'
            )
            wire = b'[card log] start ' + key + b'\n' + body
            head = b'LOG3 %d %08x\n' % (len(wire), zlib.crc32(wire))
            server.bind(('127.0.0.1', 0))
            server.listen()
            server.settimeout(6)
            port = server.getsockname()[1]
            requests = []

            def pull(offset, payload, seconds):
                def serve():
                    with server.accept()[0] as client, client.makefile(
                        'rb'
                    ) as request:
                        requests.append(
                            request.readline(64) + request.readline(16)
                        )
                        client.sendall(head + card_block(offset, payload))

                worker = threading.Thread(target=serve)
                worker.start()
                result = wii_net_run.recover_card_log(
                    '127.0.0.1', port, folder, seconds
                )
                worker.join(7)
                self.assertFalse(worker.is_alive())
                return result

            interrupted = pull(0, wire[:64], 0.45)
            self.assertEqual(interrupted['verified_bytes'], 64)
            finished = pull(64, wire[64:], 5)
            self.assertEqual(finished['status'], 'complete')
            self.assertEqual(finished['resumed_from'], 64)
            self.assertEqual(
                requests, [key + b'\n00000000\n', key + b'\n00000040\n']
            )
            self.assertEqual((Path(folder) / 'card.log').read_bytes(), body)
            self.assertFalse((Path(folder) / 'card-log.partial').exists())


class CardLogRun(Harness):
    """A run whose live stream misses lines the card log has."""

    def test_intact_live_capture_does_not_wait_for_card_readback(self):
        g = self.start('live-log', '--card-log', '--card-log-wait', '0.1')
        with g.connect() as stream:
            stream.sendall(g.lines(['done: exit 0', 'END']))
            result = self.result()
        self.assertEqual(result['status'], 'ok')
        self.assertEqual(result['card_log']['status'], 'not-needed')

    def test_completed_run_keeps_live_gap_and_recovered_log_separate(self):
        with socket.socket() as server:
            server.bind(('127.0.0.1', 0))
            server.listen()
            server.settimeout(6)
            g = self.start(
                'card-log',
                '--card-log',
                '--card-log-wait',
                '5',
                '--loader-port',
                str(server.getsockname()[1] - 1),
            )
            key = (
                wii_net_run.arm_card_log(self.run_dir)
                .partition('=')[2]
                .encode('ascii')
            )
            body = (b'missing live line\ndone: exit 0\n'
                    b'[card log] exit 0, dropped 0\n')
            wire = b'[card log] start ' + key + b'\n' + body
            with g.connect() as stream:
                g.rec('missing live line\n')
                stream.sendall(g.lines(['done: exit 0', 'END']))
                with server.accept()[0] as request, request.makefile(
                    'rb'
                ) as commands:
                    request.settimeout(3)
                    self.assertEqual(commands.readline(64), key + b'\n')
                    self.assertEqual(commands.readline(16), b'00000000\n')
                    request.sendall(
                        b'LOG3 %d %08x\n' % (len(wire), zlib.crc32(wire))
                        + card_block(0, wire)
                    )
                    self.assertEqual(commands.readline(16), b'ACK\n')
            result = self.result()
        self.assertEqual(result['records']['gaps'], 1)
        self.assertEqual(result['card_log']['status'], 'complete')
        self.assertNotIn('missing live line', self.log())
        self.assertEqual((Path(self.run_dir) / 'card.log').read_bytes(), body)


class Closing(Harness):
    """How a run ends."""

    def test_exception_after_reset(self):
        # The loader starts after the game is gone. Only this run's
        # complete, bounded record counts.
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as server:
            server.bind(('127.0.0.1', 0))
            server.settimeout(15)
            folder = os.path.join(self.tmp, 'panic')
            token = wii_net_run.arm_crash(folder)
            with self.assertRaises(FileExistsError):
                wii_net_run.arm_crash(folder)
            key = bytes.fromhex(token.split('=')[1])
            g = self.start(
                'panic',
                '--crash-log',
                '--loader-port',
                str(server.getsockname()[1]),
                '--crash-wait',
                '6',
            )
            s = g.connect()
            s.sendall(g.lines(['before the exception']))
            reset_close(s)
            request, peer = server.recvfrom(64)
            self.assertEqual(request, b'XCR1' + key)
            words = (
                [3, 0x81234560, 0x81234504, 0, 1, 2, 3, 4, 5]
                + list(range(32))
                + [2, 0x81234504, 0x80001000]
                + [0] * 14
            )
            pkt = request + struct.pack('>58I', *words)
            self.assertIsNone(wii_net_run.decode_crash(pkt[:-1], key))
            self.assertIsNone(wii_net_run.decode_crash(pkt, bytes(16)))
            words[41] = 17
            self.assertIsNone(
                wii_net_run.decode_crash(
                    request + struct.pack('>58I', *words), key
                )
            )
            server.sendto(pkt, peer)
            result = self.result()
            self.assertEqual(result['status'], 'failed')
            self.assertIn('DSI exception (3) at 81234560', result['reason'])
            self.assertNotIn(token, str(result))
            with open(os.path.join(folder, result['exception'])) as f:
                text = f.read()
            self.assertIn('r28 0000001c 0000001d 0000001e 0000001f', text)
            self.assertIn('callers: 81234504 80001000', text)

    def test_fin_with_end(self):
        g = self.start('fin1')
        s = g.connect()
        s.sendall(g.lines(['a line', 'another']))
        s.sendall(
            g.rec('END\n')
        )  # (the game's END is the record of a line "END")
        with s.makefile('rb') as reply:
            self.assertEqual(reply.readline(), b'ACK\n')
        s.close()
        r = self.result()
        self.assertEqual(r['status'], 'ok')
        self.assertEqual(r['end'], 'END')
        self.assertEqual(
            r['close'], 'ours'
        )  # (END ends the run before the close is read)
        self.assertIn('a line', self.log())

    def test_fin_lost(self):
        g = self.start('fin2')
        s = g.connect()
        s.sendall(g.lines(['x']))
        s.close()
        r = self.result()
        self.assertEqual(r['status'], 'lost')
        self.assertEqual(r['close'], 'fin')
        self.assertIsNone(r['end'])

    def test_reset(self):
        g = self.start('rst1')
        s = g.connect()
        s.sendall(g.lines(['x', 'y']))
        time.sleep(0.3)
        reset_close(s)
        r = self.result()
        self.assertEqual(r['status'], 'lost')
        self.assertEqual(r['close'], 'reset')
        self.assertEqual(r['closes'], ['reset'])

    def test_exit_line_without_end(self):
        g = self.start('ex1', '--idle', '60')
        s = g.connect()
        t0 = time.time()
        s.sendall(
            g.lines(
                [
                    '[beat] 5s: 10 frames (+10); x',
                    'log stream: 1 connection(s), 3 line(s) sent',
                    'done: exit 0',
                ]
            )
        )
        s.close()
        r = self.result()
        self.assertLess(
            time.time() - t0, 15, 'waited for a reconnect after the exit line'
        )
        self.assertEqual(r['status'], 'ok')
        self.assertEqual(r['end'], 'exit-line')
        self.assertEqual(r['exit_code'], 0)
        self.assertEqual(r['close'], 'fin')

    def test_exit_line_connection_open(self):
        g = self.start('ex2', '--exit-grace', '0.5')
        s = g.connect()
        s.sendall(g.lines(['done: exit 0']))
        r = self.result()
        s.close()
        self.assertEqual(r['status'], 'ok')
        self.assertEqual(r['exit_code'], 0)
        self.assertEqual(r['close'], 'ours')

    def test_fatal_exit_is_failed(self):
        # A fatal error's way out is `done: exit 3` (app_wii.c).
        # `[mmu] fatal:` is not a failure pattern.
        g = self.start('ex4', '--exit-grace', '0.5')
        s = g.connect()
        s.sendall(
            g.lines(
                [
                    '[heap] zone-in: x',
                    '[mmu] fatal: no page for 0x12345678',
                    'done: exit 3',
                ]
            )
        )
        r = self.result()
        s.close()
        self.assertEqual(r['status'], 'failed')
        self.assertEqual(r['exit_code'], 3)
        self.assertEqual(r['end'], 'exit-line')
        self.assertIn('exit 3', r['reason'])
        self.assertEqual(self.rc, 1)

    def test_nonzero_exit_with_end_is_failed(self):
        g = self.start('ex5')
        s = g.connect()
        s.sendall(g.lines(['done: exit 1']) + g.rec('END\n'))
        s.close()
        r = self.result()
        self.assertEqual(r['status'], 'failed')
        self.assertEqual(r['end'], 'END')
        self.assertIn('exit 1', r['reason'])

    def test_exit_grace_covers_a_slow_close(self):
        # The game's log_close and stream close can take up to 4.5 s after
        # the exit line. The default grace sees the close.
        g = self.start('ex6', '--idle', '30')
        s = g.connect()
        s.sendall(g.lines(['done: exit 0']))
        time.sleep(4.0)
        s.close()
        r = self.result()
        self.assertEqual(r['status'], 'ok')
        self.assertEqual(r['close'], 'fin')

    def test_end_pattern_on_the_exit_line_says_exit_line(self):
        g = self.start('ex7', '--end', '^done: exit', '--exit-grace', '0.5')
        s = g.connect()
        s.sendall(g.lines(['done: exit 0']))
        r = self.result()
        s.close()
        self.assertEqual(r['status'], 'ok')
        self.assertEqual(r['end'], 'exit-line')

    def test_port_held_writes_an_error_result(self):
        held = socket.socket()
        held.bind(('127.0.0.1', self.port))
        held.listen(1)
        try:
            self.start('bind1')
            r = self.result()
        finally:
            held.close()
        self.assertEqual(r['status'], 'error')
        self.assertIn('could not listen', r['reason'])
        self.assertEqual(self.rc, 1)

    def test_failure_pattern_outranks_exit_line(self):
        g = self.start('ex3', '--exit-grace', '0.5', '--fail-grace', '0.2')
        s = g.connect()
        s.sendall(g.lines(['GUEST CRASH at 0', 'done: exit 0']))
        r = self.result()
        s.close()
        self.assertEqual(r['status'], 'failed')


class Reconnect(Harness):
    """A run that connects again."""

    def test_reconnect_same_run(self):
        g = self.start('rc1')
        s = g.connect()
        s.sendall(g.lines(['one']))
        time.sleep(0.2)
        s.close()
        s = g.connect()
        s.sendall(g.lines(['two', 'done: exit 0']))
        s.close()
        r = self.result()
        self.assertEqual(r['status'], 'ok')
        self.assertEqual(r['reconnects'], 1)
        self.assertEqual(r['closes'][0], 'fin')
        self.assertIn('two', self.log())

    def test_reconnect_other_run_refused(self):
        g = self.start('rc2')
        s = g.connect()
        s.sendall(g.lines(['mine']))
        time.sleep(0.2)
        s.close()
        other = g.connect(
            name='someone-else'
        )  # (a game of an earlier run's: refused)
        other.sendall(g.lines(['not mine']))
        time.sleep(0.5)
        s = g.connect()
        s.sendall(g.rec('back\n') + g.rec('done: exit 0\n'))
        s.close()
        other.close()
        r = self.result()
        self.assertEqual(r['refused_reconnects'], 1)
        self.assertEqual(r['refused_names'], ['someone-else'])
        self.assertNotIn('not mine', self.log())
        self.assertIn('back', self.log())
        self.assertEqual(r['status'], 'ok')

    def test_reconnect_name_as_the_game_cleans_it(self):
        # net_stream.c turns characters outside [A-Za-z0-9._-] into _ and
        # cuts the name to 47 characters.
        name = 'run+one ' + 'x' * 60
        game_name = ('run_one_' + 'x' * 60)[:47]
        g = self.start(name)
        s = g.connect(name=game_name)
        s.sendall(g.lines(['first']))
        time.sleep(0.2)
        s.close()
        s = g.connect(name=game_name)
        s.sendall(g.lines(['second', 'done: exit 0']))
        s.close()
        r = self.result()
        self.assertEqual(r.get('refused_reconnects', 0), 0)
        self.assertEqual(r['reconnects'], 1)
        self.assertIn('second', self.log())
        self.assertEqual(r['status'], 'ok')

    def test_replaced_open_connection_close_recorded(self):
        g = self.start('rc3')
        s1 = g.connect()
        s1.sendall(g.lines(['one']))
        time.sleep(0.3)
        s2 = (
            g.connect()
        )  # (the first still open: the game gave it up on its side)
        s2.sendall(g.lines(['two', 'done: exit 0']))
        s2.close()
        r = self.result()
        s1.close()
        self.assertEqual(r['reconnects'], 1)
        self.assertEqual(r['closes'][0], 'replaced')
        self.assertEqual(r['status'], 'ok')

    def test_reconnect_drains_old_socket_before_parsing_new_offsets(self):
        validating = threading.Event()
        read_hello = wii_net_run.read_hello

        def signal_reconnect(sock, seconds):
            validating.set()
            return read_hello(sock, seconds)

        with patch.object(wii_net_run, 'read_hello', signal_reconnect):
            g = self.start('drain', '--drain-replaced')
            with g.connect() as old:
                old.sendall(g.lines(['first']))
                # Withhold the second HELLO until the listener is validating
                # the reconnect, then queue a record on the original socket.
                with socket.create_connection(
                    ('127.0.0.1', self.port), timeout=2
                ) as new:
                    self.assertTrue(
                        validating.wait(4),
                        'listener did not start validating the reconnect',
                    )
                    old.sendall(g.lines(['queued on old socket']))
                    new.sendall(
                        b'HELLO WLNET2 drain\n'
                        + g.lines(['new socket', 'done: exit 0', 'END'])
                    )
                    r = self.result()
        self.assertEqual(r['status'], 'ok')
        self.assertEqual(r['reconnects'], 1)
        self.assertEqual(r['records']['gaps'], 0)
        self.assertIn('queued on old socket\n# connected again', self.log())

    def test_result_refreshed_during_the_reconnect_wait(self):
        old = (
            wii_net_run.REFRESH_SECONDS
            if hasattr(wii_net_run, 'REFRESH_SECONDS')
            else None
        )
        wii_net_run.REFRESH_SECONDS = 0.5
        try:
            g = self.start('rc4', '--idle', '6')
            s = g.connect()
            s.sendall(g.lines(['one']))
            time.sleep(0.3)
            s.close()
            time.sleep(3.0)
            age = time.time() - os.path.getmtime(
                os.path.join(self.run_dir, 'result.json')
            )
            self.assertLess(
                age,
                1.6,
                'result.json not refreshed while the listener waits for a '
                'reconnect',
            )
            self.assertEqual(self.result()['status'], 'lost')
        finally:
            if old is None:
                del wii_net_run.REFRESH_SECONDS
            else:
                wii_net_run.REFRESH_SECONDS = old


class Records(Harness):
    """Records cut, resent and damaged."""

    def test_prefix_then_whole_record_is_resent_not_bad(self):
        g = self.start('rec1')
        s = g.connect()
        first = g.rec('first line\n')
        second = g.rec('second line, the one IOS takes a prefix of\n')
        s.sendall(
            first + second[:30] + second
        )  # a prefix, then the whole record again
        s.sendall(g.rec('done: exit 0\n'))
        s.close()
        r = self.result()
        self.assertEqual(r['status'], 'ok')
        self.assertEqual(r['records']['bad'], 0)
        self.assertEqual(r['records']['resent'], 1)
        self.assertEqual(r['records']['gaps'], 0)
        self.assertEqual(self.log().count('second line'), 1)

    def test_short_prefix_then_whole_record_is_resent_not_bad(self):
        # A prefix shorter than the record's header: the next record's mark
        # comes inside the header.
        for cut in (2, 10, 24):
            g = self.start(f'recs{cut}')
            s = g.connect()
            first = g.rec('first line\n')
            second = g.rec('second line\n')
            s.sendall(first + second[:cut] + second + g.rec('done: exit 0\n'))
            s.close()
            r = self.result()
            self.assertEqual(r['records']['bad'], 0, cut)
            self.assertEqual(r['records']['resent'], 1, cut)
            self.assertEqual(r['records']['gaps'], 0, cut)
            self.assertEqual(self.log().count('second line'), 1)
            self.thread = None

    def test_short_and_long_prefix_then_whole_record(self):
        # 18 bytes of the header, then a longer prefix whose checksum fails,
        # then the whole record, as a console run sent it.
        g = self.start('recsl')
        s = g.connect()
        first = g.rec('first line\n')
        second = g.rec(
            'second line, a longer one so that a prefix of it has its header '
            'whole\n'
        )
        s.sendall(
            first
            + second[:18]
            + second[:40]
            + second
            + g.rec('done: exit 0\n')
        )
        s.close()
        r = self.result()
        self.assertEqual(r['records']['bad'], 0)
        self.assertEqual(r['records']['resent'], 1)
        self.assertEqual(r['records']['gaps'], 0)

    def test_short_garbage_header_is_bad(self):
        g = self.start('recg')
        s = g.connect()
        first = g.rec('first line\n')
        s.sendall(
            first + b'\x02Rzz' + g.rec('after\n') + g.rec('done: exit 0\n')
        )
        s.close()
        r = self.result()
        self.assertEqual(r['records']['bad'], 1)
        self.assertEqual(r['records']['resent'], 0)

    def test_corrupt_record_is_bad(self):
        g = self.start('rec2')
        s = g.connect()
        bad = bytearray(g.rec('corrupt me\n'))
        bad[-3] ^= 0x55
        g.off = 0  # (the good ones come at the offset the corrupt one held)
        s.sendall(bytes(bad) + g.rec('after\n') + g.rec('done: exit 0\n'))
        s.close()
        r = self.result()
        self.assertEqual(r['records']['bad'], 1)
        self.assertEqual(r['records']['resent'], 0)

    def test_record_cut_by_the_connection_and_sent_again(self):
        g = self.start('rec3')
        s = g.connect()
        s.sendall(g.rec('whole one\n'))
        cut = g.rec('this one is cut by the close\n')
        s.sendall(cut[:40])
        time.sleep(0.3)
        s.close()
        s = g.connect()
        s.sendall(cut + g.rec('done: exit 0\n'))
        s.close()
        r = self.result()
        self.assertEqual(r['status'], 'ok')
        self.assertEqual(r['records']['resent'], 1)
        self.assertEqual(r['records']['bad'], 0)
        self.assertEqual(r['records']['cut'], 0)
        self.assertEqual(r['records']['gaps'], 0)
        self.assertIn('this one is cut by the close', self.log())

    def test_record_cut_at_the_end_is_cut(self):
        g = self.start('rec4')
        s = g.connect()
        s.sendall(g.rec('done: exit 0\n'))
        cut = g.rec('never finished\n')
        s.sendall(cut[:35])
        time.sleep(0.3)
        s.close()
        r = self.result()
        self.assertEqual(r['records']['cut'], 1)
        self.assertEqual(r['records']['bad'], 0)

    def test_raw_bin_is_unbuffered_and_result_provisional(self):
        g = self.start('prov1', '--idle', '30')
        s = g.connect()
        s.sendall(g.lines(['hello there']))
        raw = os.path.join(self.run_dir, 'raw.bin')
        end = time.time() + 5
        while time.time() < end and not (
            os.path.exists(raw) and os.path.getsize(raw) > 40
        ):
            time.sleep(0.05)
        self.assertGreater(
            os.path.getsize(raw), 40
        )  # (on disk while the run goes on)
        with open(os.path.join(self.run_dir, 'result.json')) as f:
            early = json.load(f)
        self.assertEqual(early['status'], 'running')
        s.sendall(g.rec('done: exit 0\n'))
        s.close()
        self.assertEqual(self.result()['status'], 'ok')


SHOT_LOG = [
    'env FFXI_GX_SHOT=1500,1800,2100,2400,t90',
    '[beat] 5s: 100 frames (+100); IOS: sdio/slot0 ioctlv 7 for 0 ms '
    '(thread 1; 1 in flight, 5 calls)',
    '[beat] 10s: 100 frames (+0); IOS: sdio/slot0 ioctlv 7 for 10001 ms '
    '(thread 1; 2 in flight, 7200 calls)',
    '[beat] 15s: 100 frames (+0); mmu',
    '[beat] 20s: 1700 frames (+1600); mmu',
    '[beat] 25s: 2000 frames (+300); mmu',
    '[gx] frame 1500 written to sd:/apps/x/frame_1500_640x480.rgba',
    '[gx] frame 1800 not read back (WL_ERR_NOMEM)',
    'done: exit 0',
]


class HeldResult(Harness):
    """result.json held open by a reader."""

    def test_result_json_held_by_a_reader(self):
        # On Windows, os.replace onto a file a reader has open raises
        # PermissionError. The run goes on and the final write is tried
        # again.
        real = os.replace
        fails = {'n': 0}

        def replace(src, dst, *a, **k):
            if str(dst).endswith('result.json') and fails['n'] < 3:
                fails['n'] += 1
                raise PermissionError(13, 'Access is denied (simulated)')
            return real(src, dst, *a, **k)

        wii_net_run.os.replace = replace
        try:
            g = self.start('held1')
            s = g.connect()
            s.sendall(g.lines(['a line']))
            time.sleep(0.5)
            s.sendall(g.lines(['done: exit 0']))
            s.close()
            r = self.result()
        finally:
            wii_net_run.os.replace = real
        self.assertEqual(r['status'], 'ok')
        self.assertIn('a line', self.log())
        self.assertGreaterEqual(fails['n'], 2)


class Shots(Harness):
    """The frames asked for and what became of them."""

    def test_shot_and_stall_fields(self):
        g = self.start('shot1')
        s = g.connect()
        s.sendall(g.lines(SHOT_LOG))
        s.close()
        r = self.result()
        sh = r['shots']
        self.assertEqual(sh['asked'], [1500, 1800, 2100, 2400])
        self.assertEqual(sh['timed'], ['t90'])
        self.assertEqual(sh['written'], [1500])
        self.assertEqual(sh['not_read_back'], [1800])
        self.assertEqual(sh['unreached'], [2100, 2400])
        self.assertEqual(sh['missing'], [])
        self.assertEqual(sh['frames_reached'], 2000)
        st = r['stall']
        self.assertEqual(st['beats'], 5)
        self.assertEqual(st['silent_beats'], 2)
        self.assertEqual(st['longest_silent_run'], 2)
        self.assertEqual(st['longest_silent_run_from_s'], 10)
        self.assertEqual(len(st['long_ios']), 1)
        self.assertEqual(st['long_ios'][0]['ms'], 10001)


class Rebuild(Harness):
    """--rebuild-result."""

    def test_rebuild_result_matches_a_live_run(self):
        g = self.start('reb1')
        s = g.connect()
        s.sendall(g.lines(SHOT_LOG[:4]))
        s.close()
        time.sleep(0.2)
        s = g.connect()
        first = g.rec('[gx] frame 1500 written to x\n')
        s.sendall(first[:30] + first + g.rec('done: exit 0\n'))
        s.close()
        live = self.result()
        os.remove(os.path.join(self.run_dir, 'result.json'))
        rebuilt = wii_net_run.rebuild_result(self.run_dir)
        self.assertTrue(rebuilt['rebuilt'])
        self.assertEqual(rebuilt['status'], 'ok')
        self.assertEqual(rebuilt['end'], 'exit-line')
        self.assertEqual(rebuilt['records'], live['records'])
        self.assertEqual(rebuilt['shots'], live['shots'])
        self.assertEqual(rebuilt['stall'], live['stall'])
        self.assertEqual(rebuilt['reconnects'], 1)
        self.assertEqual(rebuilt['lines'], live['lines'])
        # a folder with a result is left alone
        self.assertIsNone(wii_net_run.rebuild_result(self.run_dir))

    def test_rebuild_no_exit_line_is_lost(self):
        d = os.path.join(self.tmp, 'reb2')
        os.makedirs(d)
        with open(os.path.join(d, 'log.txt'), 'w') as f:
            f.write('# HELLO WLNET2 reb2\n[beat] 5s: 10 frames (+10); x\n')
        r = wii_net_run.rebuild_result(d)
        self.assertEqual(r['status'], 'lost')
        self.assertEqual(r['lines'], 1)
        self.assertEqual(wii_net_run.main(['--rebuild-result', d]), 0)

    def age(self, d, seconds):
        t = time.time() - seconds
        for n in os.listdir(d):
            os.utime(os.path.join(d, n), (t, t))

    def test_rebuild_replaces_a_provisional_result(self):
        d = os.path.join(self.tmp, 'reb3')
        os.makedirs(d)
        with open(os.path.join(d, 'log.txt'), 'w') as f:
            f.write('done: exit 0\n')
        with open(os.path.join(d, 'result.json'), 'w') as f:
            json.dump({'status': 'running'}, f)
        self.age(d, 300)
        self.assertEqual(wii_net_run.rebuild_result(d)['status'], 'ok')

    def test_rebuild_leaves_a_live_provisional_result(self):
        # Its listener may still be going: a rebuilt `ok` would let
        # --prev-run go on too early.
        d = os.path.join(self.tmp, 'reb4')
        os.makedirs(d)
        with open(os.path.join(d, 'log.txt'), 'w') as f:
            f.write('done: exit 0\n')
        with open(os.path.join(d, 'result.json'), 'w') as f:
            json.dump({'status': 'running'}, f)
        self.assertIsNone(wii_net_run.rebuild_result(d))
        with open(os.path.join(d, 'result.json')) as f:
            self.assertEqual(json.load(f)['status'], 'running')
        self.assertEqual(
            wii_net_run.rebuild_result(d, force=True)['status'], 'ok'
        )

    def test_rebuild_nonzero_exit_is_failed(self):
        d = os.path.join(self.tmp, 'reb5')
        os.makedirs(d)
        with open(os.path.join(d, 'log.txt'), 'w') as f:
            f.write('[mmu] fatal: no page\ndone: exit 3\n')
        r = wii_net_run.rebuild_result(d)
        self.assertEqual(r['status'], 'failed')
        self.assertIn('exit 3', r['reason'])

    def test_rebuild_many_folders_one_without_log(self):
        missing = os.path.join(self.tmp, 'reb6')
        os.makedirs(missing)
        good = os.path.join(self.tmp, 'reb7')
        os.makedirs(good)
        with open(os.path.join(good, 'log.txt'), 'w') as f:
            f.write('done: exit 0\n')
        rc = wii_net_run.main(
            ['--rebuild-result', missing, '--rebuild-result', good]
        )
        self.assertEqual(rc, 1)
        self.assertTrue(os.path.exists(os.path.join(good, 'result.json')))


class Analyze(unittest.TestCase):
    def test_exit_regex(self):
        self.assertEqual(
            wii_net_run.analyze_log(['done: exit 0\n'])['exit_code'], 0
        )
        self.assertEqual(
            wii_net_run.analyze_log(['done: exit -2'])['exit_code'], -2
        )
        self.assertIsNone(
            wii_net_run.analyze_log(['not done: exit 0'])['exit_code']
        )


if __name__ == '__main__':
    unittest.main()
