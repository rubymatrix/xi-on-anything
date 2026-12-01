"""Tests the Wii's game updater (platforms/wii/update) on the host.

  python3 tests/wii/update_test.py <out dir> <runner...>
  python3 tests/wii/update_test.py --live <out dir> <runner...>

The runner is update_test.c's program (see its header for the build). First
its unit tests run on zips made here. Then whole updates run against a swarm
on 127.0.0.1, also made here: the launcher API and an HTTP tracker on one
HTTP server, a UDP tracker, a good seeder and one whose pieces are all
damaged. The update is cut and taken up again at each stage: the metadata
and pieces, a resumed download with a damaged piece on the card, the
unpacking, then to the end, then once more (up to date).

--live uses the real HorizonXI swarm: the smallest update (2.0.2 to 2.0.3)
into a scratch game folder in <out dir>/live, checked, then deleted. Its
program needs HTTPS (build it with -DXI_UPDATE_TLS and mbedtls).
"""
import hashlib
import http.server
import io
import json
import os
import random
import shutil
import socket
import socketserver
import struct
import subprocess
import sys
import threading
import zipfile
import zlib


def benc(v):
    if isinstance(v, int):
        return b'i%de' % v
    if isinstance(v, str):
        v = v.encode()
    if isinstance(v, bytes):
        return b'%d:' % len(v) + v
    if isinstance(v, list):
        return b'l' + b''.join(benc(x) for x in v) + b'e'
    if isinstance(v, dict):
        return b'd' + b''.join(benc(k) + benc(v[k]) for k in sorted(v)) + b'e'
    raise TypeError(v)


def bdec(b, i=0):
    c = b[i : i + 1]
    if c == b'i':
        e = b.index(b'e', i)
        return int(b[i + 1 : e]), e + 1
    if c in (b'l', b'd'):
        i += 1
        out = [] if c == b'l' else {}
        while b[i : i + 1] != b'e':
            if c == b'l':
                v, i = bdec(b, i)
                out.append(v)
            else:
                k, i = bdec(b, i)
                v, i = bdec(b, i)
                out[k] = v
        return out, i + 1
    colon = b.index(b':', i)
    n = int(b[i:colon])
    return b[colon + 1 : colon + 1 + n], colon + 1 + n


def fixtures(fx):
    rnd = random.Random(7)
    src = os.path.join(fx, 'src')
    os.makedirs(os.path.join(src, 'dir'), exist_ok=True)
    words = [
        ''.join(rnd.choice('abcdefghij') for _ in range(rnd.randint(2, 9)))
        for _ in range(300)
    ]
    files = {
        'text.txt': ' '.join(rnd.choice(words) for _ in range(60000)).encode(),
        'random.bin': bytes(rnd.getrandbits(8) for _ in range(300000)),
        'zeros.bin': bytes(1 << 20),
        'dir/small.txt': b'hello wii\n',
        'empty.txt': b'',
        # long matches far back (the 32 KB window across the ring's halves)
        'repeat.bin': (bytes(rnd.getrandbits(8) for _ in range(30000)) * 9)[
            :250000
        ],
    }
    for n, d in files.items():
        with open(os.path.join(src, n), 'wb') as f:
            f.write(d)
    names = sorted(files)

    def write(zname, method, level=None, dirs=False):
        with zipfile.ZipFile(
            os.path.join(fx, zname), 'w', method, compresslevel=level
        ) as z:
            if dirs:
                z.writestr(zipfile.ZipInfo('dir/'), b'')
            for n in names:
                z.write(os.path.join(src, n), n)

    write('stored.zip', zipfile.ZIP_STORED)
    write('deflate.zip', zipfile.ZIP_DEFLATED, 9)
    write('fast.zip', zipfile.ZIP_DEFLATED, 1)
    write('level0.zip', zipfile.ZIP_DEFLATED, 0)
    with zipfile.ZipFile(os.path.join(fx, 'mixed.zip'), 'w') as z:
        z.writestr(zipfile.ZipInfo('dir/'), b'')
        for i, n in enumerate(names):
            z.write(
                os.path.join(src, n),
                n,
                zipfile.ZIP_DEFLATED if i % 2 else zipfile.ZIP_STORED,
            )
    zip64(os.path.join(fx, 'zip64.zip'), [(n, files[n]) for n in names])
    # one deflated file with a byte of its data changed
    with zipfile.ZipFile(
        os.path.join(fx, 'corrupt.zip'), 'w', zipfile.ZIP_DEFLATED
    ) as z:
        z.write(os.path.join(src, 'text.txt'), 'text.txt')
    b = bytearray(open(os.path.join(fx, 'corrupt.zip'), 'rb').read())
    b[30 + len('text.txt') + 5000] ^= 0x10
    open(os.path.join(fx, 'corrupt.zip'), 'wb').write(bytes(b))


def zip64(path, items):
    """A zip in zip64's form throughout.

    Each central record's sizes and offset are in its zip64 extra field, and
    it has the zip64 end record and its locator. Python's zipfile writes
    these only past 4 GB.
    """
    out, cd = bytearray(), bytearray()
    for i, (name, data) in enumerate(items):
        nb = name.encode()
        method = 8 if i % 2 == 0 else 0
        comp = data
        if method:
            c = zlib.compressobj(6, zlib.DEFLATED, -15)
            comp = c.compress(data) + c.flush()
        crc = zlib.crc32(data)
        off = len(out)
        ex = struct.pack('<HHQQ', 1, 16, len(data), len(comp))
        out += struct.pack(
            '<IHHHHHIIIHH',
            0x04034B50,
            45,
            0,
            method,
            0,
            0,
            crc,
            0xFFFFFFFF,
            0xFFFFFFFF,
            len(nb),
            len(ex),
        )
        out += nb + ex + comp
        cex = struct.pack('<HHQQQ', 1, 24, len(data), len(comp), off)
        cd += struct.pack(
            '<IHHHHHHIIIHHHHHII',
            0x02014B50,
            45,
            45,
            0,
            method,
            0,
            0,
            crc,
            0xFFFFFFFF,
            0xFFFFFFFF,
            len(nb),
            len(cex),
            0,
            0,
            0,
            0,
            0xFFFFFFFF,
        )
        cd += nb + cex
    cdoff = len(out)
    out += cd
    e64 = len(out)
    out += struct.pack(
        '<IQHHIIQQQQ',
        0x06064B50,
        44,
        45,
        45,
        0,
        0,
        len(items),
        len(items),
        len(cd),
        cdoff,
    )
    out += struct.pack('<IIQI', 0x07064B50, 0, e64, 1)
    out += struct.pack(
        '<IHHHHIIH',
        0x06054B50,
        0,
        0,
        0xFFFF,
        0xFFFF,
        0xFFFFFFFF,
        0xFFFFFFFF,
        0,
    )
    open(path, 'wb').write(bytes(out))


class Torrent:
    """A single-file torrent: its info dictionary and hash."""

    def __init__(self, name, data, plen=16384):
        self.name, self.data, self.plen = name, data, plen
        pieces = b''.join(
            hashlib.sha1(data[i : i + plen]).digest()
            for i in range(0, len(data), plen)
        )
        self.info = benc(
            {
                'name': name,
                'length': len(data),
                'piece length': plen,
                'pieces': pieces,
            }
        )
        self.hash = hashlib.sha1(self.info).digest()
        self.npieces = (len(data) + plen - 1) // plen


def recv_all(s, n):
    b = b''
    while len(b) < n:
        k = s.recv(n - len(b))
        if not k:
            raise EOFError
        b += k
    return b


def seeder(torrents, bad=False):
    by_hash = {t.hash: t for t in torrents}
    served = {'blocks': 0}

    class H(socketserver.BaseRequestHandler):
        """One peer connection."""

        def handle(self):
            s = self.request
            try:
                hs = recv_all(s, 68)
                t = by_hash.get(hs[28:48])
                if hs[0] != 19 or not t:
                    return
                s.sendall(
                    bytes([19])
                    + b'BitTorrent protocol'
                    + bytes([0, 0, 0, 0, 0, 0x10, 0, 0])
                    + t.hash
                    + b'-PY0001-'
                    + bytes(12)
                )
                ext = benc(
                    {'m': {'ut_metadata': 2}, 'metadata_size': len(t.info)}
                )
                def send(mid, p):
                    s.sendall(struct.pack('>IB', len(p) + 1, mid) + p)

                send(20, b'\0' + ext)
                bf = bytearray((t.npieces + 7) // 8)
                for i in range(t.npieces):
                    bf[i // 8] |= 0x80 >> (i % 8)
                send(5, bytes(bf))
                their_meta = 0
                while True:
                    n = struct.unpack('>I', recv_all(s, 4))[0]
                    if not n:
                        continue
                    m = recv_all(s, n)
                    if m[0] == 2:
                        send(1, b'')
                    elif m[0] == 6:
                        i, begin, ln = struct.unpack('>III', m[1:13])
                        block = bytearray(
                            t.data[
                                i * t.plen + begin : i * t.plen + begin + ln
                            ]
                        )
                        if bad:
                            block[0] ^= 0xFF
                        served['blocks'] += 1
                        send(7, struct.pack('>II', i, begin) + bytes(block))
                    elif m[0] == 20 and m[1] == 0:
                        d, _ = bdec(m[2:])
                        their_meta = d.get(b'm', {}).get(b'ut_metadata', 0)
                    elif m[0] == 20 and m[1] == 2 and their_meta:
                        d, _ = bdec(m[2:])
                        p = d[b'piece']
                        chunk = t.info[p * 16384 : (p + 1) * 16384]
                        send(
                            20,
                            bytes([their_meta])
                            + benc(
                                {
                                    'msg_type': 1,
                                    'piece': p,
                                    'total_size': len(t.info),
                                }
                            )
                            + chunk,
                        )
            except (EOFError, ConnectionError, OSError):
                pass

    srv = socketserver.ThreadingTCPServer(('127.0.0.1', 0), H)
    srv.daemon_threads = True
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv, served


def udp_tracker(peers_blob):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(('127.0.0.1', 0))
    hits = {'announce': 0}

    def serve():
        while True:
            try:
                b, a = s.recvfrom(2048)
            except OSError:
                return
            if len(b) >= 16 and struct.unpack('>QII', b[:16])[1] == 0:
                s.sendto(
                    struct.pack(
                        '>IIQ', 0, struct.unpack('>I', b[12:16])[0], 0x1234
                    ),
                    a,
                )
            elif len(b) >= 98 and struct.unpack('>I', b[8:12])[0] == 1:
                hits['announce'] += 1
                s.sendto(
                    struct.pack(
                        '>IIIII', 1, struct.unpack('>I', b[12:16])[0], 60, 0, 2
                    )
                    + peers_blob(),
                    a,
                )

    threading.Thread(target=serve, daemon=True).start()
    return s, hits


def http_server(state):
    class H(http.server.BaseHTTPRequestHandler):
        """The launcher API and the HTTP tracker."""

        def log_message(self, *a):
            pass

        def do_GET(self):  # pylint: disable=invalid-name
            if self.path.startswith('/api/update-game'):
                body = json.dumps(state['list']).encode()
                ctype = 'application/json'
            elif self.path.startswith('/announce'):
                state['http_announces'] = state.get('http_announces', 0) + 1
                body = benc({'interval': 60, 'peers': state['peers']()})
                ctype = 'text/plain'
            else:
                self.send_response(404)
                self.end_headers()
                return
            self.send_response(200)
            self.send_header('Content-Type', ctype)
            # The list chunked, as some servers send it. The tracker with a
            # length.
            if ctype == 'application/json':
                self.send_header('Transfer-Encoding', 'chunked')
                self.end_headers()
                for i in range(0, len(body), 1000):
                    c = body[i : i + 1000]
                    self.wfile.write(b'%x\r\n' % len(c) + c + b'\r\n')
                self.wfile.write(b'0\r\n\r\n')
            else:
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                self.wfile.write(body)

    http.server.HTTPServer.protocol_version = 'HTTP/1.1'
    srv = http.server.ThreadingHTTPServer(('127.0.0.1', 0), H)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv


def make_update_zip(entries):
    b = io.BytesIO()
    with zipfile.ZipFile(b, 'w') as z:
        for name, data, method in entries:
            if name.endswith('/'):
                z.writestr(zipfile.ZipInfo(name), b'')
            else:
                z.writestr(name, data, method)
    return b.getvalue()


def run(runner, args, expect):
    r = subprocess.run(runner + ['run'] + args,
                       capture_output=True,
                       text=True,
                       timeout=600,
                       check=False)
    out = r.stdout + r.stderr
    print('\n'.join('    ' + l for l in out.strip().splitlines()[-14:]))
    if r.returncode != expect:
        cmd = ' '.join(args)
        raise SystemExit(f'update-test: run {cmd}: '
                         f'exit {r.returncode}, expected {expect}')
    return out


def swarm(out, runner):
    rnd = random.Random(11)
    g = 'SquareEnix/FINAL FANTASY XI/'
    a_dat = bytes(rnd.getrandbits(8) for _ in range(100000))
    readme = ('the readme ' * 3000).encode()
    b_dat = bytes(rnd.getrandbits(8) for _ in range(150000))
    new2 = ('new file ' * 9000).encode()
    za = make_update_zip(
        [
            (g + 'ROM/1/1.DAT', a_dat, zipfile.ZIP_STORED),
            (g + 'readme.txt', readme, zipfile.ZIP_DEFLATED),
            ('addons/foo/foo.lua', b'print(1)', zipfile.ZIP_DEFLATED),
            (g + 'ROM/2/', b'', 0),
        ]
    )
    zb = make_update_zip(
        [
            (g + 'ROM/1/1.DAT', b_dat, zipfile.ZIP_DEFLATED),
            (g + 'new/2.DAT', new2, zipfile.ZIP_DEFLATED),
        ]
    )
    ta, tb = Torrent('Test-1_1.zip', za), Torrent('Test-1_2.zip', zb)
    good, good_n = seeder([ta, tb])
    bad, bad_n = seeder([ta, tb], bad=True)
    seeders = [good.server_address[1], bad.server_address[1]]
    def blob():
        return b''.join(
            socket.inet_aton('127.0.0.1') + struct.pack('>H', p)
            for p in seeders)

    state = {'peers': blob}
    web = http_server(state)
    udp, udp_hits = udp_tracker(blob)
    hp, up = web.server_address[1], udp.getsockname()[1]

    def magnet(t):
        return (
            f'magnet:?xt=urn:btih:{t.hash.hex()}&dn={t.name}&xl={len(t.data)}'
            f'&tr=udp%3A%2F%2F127.0.0.1%3A{up}%2Fannounce'
            f'&tr=http%3A%2F%2F127.0.0.1%3A{hp}%2Fannounce'
        )

    state['list'] = [
        {
            'deleteFiles': [],
            'updateZipName': '',
            'updateMagnetLink': '',
            'version': 1,
            'marketingVersion': '1.0.0',
        },
        {
            'deleteFiles': [],
            'updateZipName': ta.name,
            'updateMagnetLink': magnet(ta),
            'version': 2,
            'marketingVersion': '1.1.0',
        },
        {
            'deleteFiles': [g + 'old.dat', 'addons/x'],
            'updateZipName': tb.name,
            'updateMagnetLink': magnet(tb),
            'version': 3,
            'marketingVersion': '1.2.0',
        },
    ]
    root = os.path.join(out, 'swarm')
    shutil.rmtree(root, ignore_errors=True)
    game, work = os.path.join(root, 'FINAL FANTASY XI'), os.path.join(
        root, 'xi-update'
    )
    os.makedirs(os.path.join(game, 'ROM', '1'))
    open(os.path.join(game, 'version.json'), 'w').write('{"version": "1.0.0"}')
    open(os.path.join(game, 'old.dat'), 'wb').write(b'old')
    open(os.path.join(game, 'ROM', '1', '1.DAT'), 'wb').write(b'the old one')
    base = [
        '--game',
        game,
        '--api',
        f'http://127.0.0.1:{hp}/api',
        '--loopback',
        '--peers',
        '4',
    ]
    logs = ''

    print('  check:')
    o = run(runner, base, 0)
    assert (
        'pending=2' in o and 'installed=1 ' in o
    ), 'check: 2 pending from update 1'
    assert not os.path.exists(work), 'check made nothing'

    print('  cut after 4 pieces:')
    logs += run(runner, base + ['--apply', '--stop-pieces', '4'], 3)
    part = os.path.join(work, ta.name)
    for ext in ('.part', '.state', '.info'):
        assert os.path.exists(part + ext), 'kept: ' + ext
    assert os.path.getsize(part + '.part') == len(
        za
    ), 'the .part made whole at the start'
    assert (
        open(os.path.join(game, 'version.json')).read()
        == '{"version": "1.0.0"}'
    )

    print('  a kept piece damaged on the card, cut after 6:')
    st = open(part + '.state', 'rb').read()
    bits = st[44:]
    first = next(
        i for i in range(ta.npieces) if bits[i // 8] & (0x80 >> (i % 8))
    )
    with open(part + '.part', 'r+b') as f:
        f.seek(first * ta.plen + 3)
        c = f.read(1)
        f.seek(first * ta.plen + 3)
        f.write(bytes([c[0] ^ 1]))
    o = run(runner, base + ['--apply', '--stop-pieces', '6'], 3)
    logs += o
    assert '(1 failed their check)' in o, 'the damaged piece found'
    assert (
        'info dictionary from' in o
    ), 'the info dictionary from the card, not the peers'

    print('  downloaded, cut after the first file unpacked:')
    o = run(runner, base + ['--apply', '--stop-extract', '1'], 3)
    logs += o
    assert (
        os.path.exists(part)
        and not os.path.exists(part + '.part')
        and not os.path.exists(part + '.state')
    )
    assert open(part, 'rb').read() == za, 'the zip as seeded'
    assert (
        open(os.path.join(game, 'version.json')).read()
        == '{"version": "1.0.0"}'
    ), 'not marked before the end'

    print('  to the end (on the worker thread):')
    o = run(runner, base + ['--apply', '--thread'], 0)
    logs += o
    assert 'already downloaded' in o
    def rd(*p):
        with open(os.path.join(game, *p), 'rb') as f:
            return f.read()

    assert rd('ROM', '1', '1.DAT') == b_dat, '1.DAT is the second update\'s'
    assert rd('readme.txt') == readme and rd('new', '2.DAT') == new2
    assert not os.path.exists(
        os.path.join(game, 'old.dat')
    ), 'deleteFiles removed'
    assert not os.path.exists(
        os.path.join(game, 'addons')
    ) and not os.path.exists(os.path.join(root, 'addons'))
    assert json.loads(rd('version.json')) == {'version': '1.2.0', 'update': 3}
    left = [f for f in os.listdir(work)]
    assert not left, f'the work folder emptied: {left}'
    for _, _, fs in os.walk(game):
        assert not [
            f for f in fs if f.endswith('.xiu')
        ], 'no temporary files left'

    print('  once more:')
    o = run(runner, base + ['--apply'], 0)
    assert 'up to date' in o
    assert 'failed its check' in logs, 'the damaged seeder\'s pieces refused'
    assert udp_hits['announce'] and state.get(
        'http_announces'
    ), 'both trackers asked'
    blocks, damaged = good_n['blocks'], bad_n['blocks']
    udps, https = udp_hits['announce'], state['http_announces']
    print(f'  swarm: good seeder served {blocks} blocks, the damaged one '
          f'{damaged}; {udps} UDP and {https} HTTP announces')
    for s in (good, bad, web):
        s.shutdown()
    udp.close()
    shutil.rmtree(root, ignore_errors=True)


def live(out, runner):
    root = os.path.join(out, 'live')
    shutil.rmtree(root, ignore_errors=True)
    game = os.path.join(root, 'FINAL FANTASY XI')
    os.makedirs(game)
    open(os.path.join(game, 'version.json'), 'w').write('{"version":"2.0.2"}')
    try:
        o = run(runner, ['--game', game, '--apply', '--only', '1'], 0)
        v = json.load(open(os.path.join(game, 'version.json')))
        assert v['version'] == '2.0.3', v
        files = [
            os.path.relpath(os.path.join(d, f), game)
            for d, _, fs in os.walk(game)
            for f in fs
        ]
        print('  live: now', v, '; files:', files)
        print(
            '  live: zip entries left out:',
            [l for l in o.splitlines() if 'left out' in l],
        )
    finally:
        shutil.rmtree(root, ignore_errors=True)
    print('live: passed (scratch folder deleted)')


def main():
    args = sys.argv[1:]
    if args and args[0] == '--live':
        live(args[1], args[2:])
        return
    out, runner = args[0], args[1:]
    fx = os.path.join(out, 'fixtures')
    shutil.rmtree(fx, ignore_errors=True)
    os.makedirs(fx)
    fixtures(fx)
    r = subprocess.run(runner + ['unit', fx], check=False)
    if r.returncode:
        raise SystemExit('update-test: unit tests failed')
    swarm(out, runner)
    print('update-test: passed')


if __name__ == '__main__':
    main()
