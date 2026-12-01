#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Runs programs on a real Wii over Wi-Fi, with no SD card swaps.

Each run sends the DOL with wiiload (the Homebrew Channel's loader,
WIILOAD=tcp:<wii ip>) and the run's options as arguments. The program's log
and the files it writes come back over one TCP connection
(platforms/wii/net_stream.h) and are saved under an output folder. The run
ends on its end line, a failure pattern or a silence. QUIT then sends the
program back to the Homebrew Channel so the next run can be loaded.

  tools/wii_net_run.py --wii 192.168.1.50 --dol build/wii/host_wii.dol \\
      --name signin --arg "--server example.net" --out build/wii/netruns

  tools/wii_net_run.py --wii 192.168.1.50 --runs runs.txt \\
      --out build/wii/netruns

A runs file has one run a line: `name dol option option ...` (shell quoting;
`#` starts a comment; a relative dol is relative to the file). The options
are the program's own arguments, as in a line of run.args
(platforms/wii/main_wii.c). The tool adds net= and run= itself.

Which end connects (--mode):
  dial    (default) the program listens (net=listen:<port>) and this tool
          connects to the Wii. It needs only an outgoing connection, so it
          works through any NAT on this side, WSL2's default included.
  listen  this tool listens on --port and the program connects to --pc-ip
          (net=<pc ip>:<port>). The Wii must reach the PC: Windows'
          python.exe with a firewall rule, WSL2 mirrored networking, or a
          netsh portproxy plus a firewall rule. --pc-ip is the address the
          Wii sees (default: the local address of a route to the Wii).

Under WSL2's default NAT, the LAN cannot reach a listener in WSL, and WSL
cannot reach a listener on Windows through its firewall. WSL can connect out
to the LAN (dial: the real Wii), and Windows can connect to 127.0.0.1 of a
listener in WSL (listen: Dolphin, with netrun.txt holding
`net=127.0.0.1:7777` and this tool run with --no-load --mode listen
--pc-ip 127.0.0.1 --port 7777).

The resident loader (--loader build/wii/xi-loader.dol, platforms/wii/loader)
replaces wiiload through the Homebrew Channel for every run. It waits on
--loader-port (7779) and comes back after every run: its exit, a crash or
the watchdog. The Homebrew Channel's network start can fail with no second
try, so skipping it matters. The first run sends the loader through the
Homebrew Channel (wiiload <loader> --program=net:7779). Each run then sends
the loader "PROGRAM <size> <crc32>" (the DOL, or "HAVE" when the card's copy
matches), the loader's own DOL for its copy in MEM2 ("LOADER"), the run's
arguments ("ARGS", each ended by a 0) and "GO". Reset while the loader waits
goes back to the Homebrew Channel. --send-only delivers the run and nothing
else; the log stream is then taken by a listener of its own:

  tools/wii_net_run.py --wii 192.168.1.50 --send-only \\
      --loader build/wii/xi-loader.dol --dol build/wii/xi-on-anything.dol \\
      --name signin --mode listen --pc-ip 192.168.1.10 --port 7777 --arg ...

Output, per run, in <out>/<name>/: log.txt (every log line), files/<name>
(what the run wrote: profile<N>.txt, play/<screenshot>, ...), result.json.
The exit status is 0 when every run ended "ok".

result.json fields:
  status    running (written at accept and every 15 s, the reconnect wait
            included; an old one means its listener is gone), ok, lost,
            failed, idle, timeout or error (a port another listener holds
            included). ok is END or the game's `done: exit 0` line (`end`:
            "END" or "exit-line"). The exit line waits --exit-grace for END
            and no reconnect. `done: exit N` with N not 0 is failed, reason
            "exit N". A refresh that fails (Windows: a reader has the file
            open) is tried again; the final write is tried for 10 s.
  close     how the connection ended: fin, reset, error, or ours (END, QUIT
            or the exit line came first). closes lists each; "replaced" is
            one still open when the game connected again.
  records   expected, repeated, resent (a whole record after a prefix of
            itself: IOS took a prefix and the game sent it again, by
            design), bad (a checksum that never came right, or a header that
            was not one), cut (a record the connection ended in), gaps.
  shots     asked (FFXI_GX_SHOT's frames), written, not_read_back,
            unreached (asked, beyond the frames the beats reached), missing,
            frames_reached.
  stall     beats, silent_beats (beats with +0 frames), longest_silent_run,
            long_ios (calls of 2 s or more logged in a beat).

A reconnection whose HELLO line names another run is refused
(refused_reconnects). The name is compared as the game cleans it and with
the first connection's HELLO. raw.bin is written unbuffered.
`--rebuild-result <run folder>` writes result.json (`rebuilt`: true) from
log.txt and raw.bin for a folder that has none, or a provisional one
unchanged for 60 s (--force-rebuild: any).
"""
import argparse
import glob
import hashlib
import io
import json
import os
import re
import select
import shlex
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib

DEFAULT_FAIL = (r'freeze: no new frame|stall: no scheduling|GUEST CRASH|'
                r'script stopped at line|\*\*\* CRASH')
HBC_PORT = 4299  # the Homebrew Channel's wiiload port


def parse_head(head):
    """A record header's offset, length and checksum (ValueError if not)."""
    return int(head[0:8], 16), int(head[9:13], 16), int(head[14:22], 16)


class Stream:
    """net_stream.h's protocol on a socket: log lines, FILE records, END."""

    def __init__(self, sock, shared=None, strict=False):
        self.sock = sock
        self.buf = bytearray()
        self.need = 0  # bytes of a file still to come
        self.file = None
        self.file_name = None
        self.closed = False
        self.strict = strict
        self.gap = False
        # WLNET2: after the HELLO line the stream is records. Each is kept
        # only when its checksum is right and its offset is the next wanted,
        # which drops the bytes the console's IOS sends twice. `shared` keeps
        # that offset and the counts across the run's connections.
        self.framed = False
        self.raw = bytearray()
        self.shared = shared if shared is not None else {}
        self.shared.setdefault('expected', 0)
        self.shared.setdefault('repeated', 0)
        self.shared.setdefault('bad', 0)
        self.shared.setdefault('gaps', 0)
        # Records that came whole after a prefix of themselves: not errors.
        self.shared.setdefault('resent', 0)
        # (offset, length, crc) of a record whose checksum failed: bad
        # unless it is resent.
        self.shared.setdefault('suspect', {})
        # The same for a record cut by the connection's end: cut unless
        # resent.
        self.shared.setdefault('partial', {})
        # A prefix of a record shorter than its header (the next record's
        # mark inside it): bad unless a whole record starting with it comes
        # next.
        self.shared.setdefault('short', [])

    MARK = b'\x02R'
    # A header's start.
    HEX_HEAD = re.compile(
        rb'^[0-9a-fA-F]{0,8}(?: [0-9a-fA-F]{0,4}(?: [0-9a-fA-F]{0,8})?)?$')
    HEAD = 25  # \x02 R offset(8) space length(4) space crc(8) \n

    def feed(self, data, on_line, on_file, on_end, on_hello):
        if self.framed:
            self.raw += data
            data = self.unframe()
            if not data:
                return
        self.feed_plain(data, on_line, on_file, on_end, on_hello)

    def unframe(self):
        """The payloads of the complete next-wanted records, in order."""
        out = bytearray()
        sh = self.shared
        while True:
            at = self.raw.find(self.MARK)
            if at < 0:
                del self.raw[:max(0, len(self.raw) - 1)]
                return out
            if at:
                del self.raw[:at]
            if len(self.raw) < self.HEAD:
                return out
            head = bytes(self.raw[2:self.HEAD - 1])
            try:
                off, length, crc = parse_head(head)
                ok = (head[8:9] == b' ' and head[13:14] == b' ' and
                      self.raw[self.HEAD - 1] == 0x0A and 0 < length <= 4096)
            except ValueError:
                ok = False
            if not ok:
                nxt = self.raw.find(self.MARK, 2, self.HEAD + 1)
                if nxt > 0 and self.HEX_HEAD.match(bytes(self.raw[2:nxt])):
                    # A header cut by the next record: IOS took 2-24 bytes.
                    # It counts as resent when the whole one comes next.
                    sh['short'].append(bytes(self.raw[:nxt]))
                    del self.raw[:nxt]
                    continue
                sh['bad'] += 1
                del self.raw[:1]
                continue
            if len(self.raw) < self.HEAD + length:
                return out
            payload = bytes(self.raw[self.HEAD:self.HEAD + length])
            if zlib.crc32(payload) & 0xFFFFFFFF != crc:
                # Most often a prefix IOS took, with the next record or this
                # one again behind it. Resynchronise at the next mark; it is
                # corruption only if the whole record never comes.
                sh['suspect'][(off, length, crc)] = True
                del self.raw[:1]
                continue
            key = (off, length, crc)
            whole = bytes(self.raw[:self.HEAD])
            del self.raw[:self.HEAD + length]
            # Every earlier prefix of this record counts as one resend.
            hit = sh['suspect'].pop(key, None) is not None
            hit = sh['partial'].pop(key, None) is not None or hit
            left = [p for p in sh['short'] if not whole.startswith(p)]
            if len(left) < len(sh['short']):
                hit = True
            sh['bad'] += len(left)
            sh['short'] = []
            if hit:
                sh['resent'] += 1
            if off == sh['expected']:
                out += payload
                sh['expected'] += length
            elif off < sh['expected']:
                sh['repeated'] += 1
            else:
                sh['gaps'] += 1  # bytes lost: a connection given up mid-send
                if self.strict:
                    self.gap = True
                    return out
                out += payload
                sh['expected'] = off + length

    def note_partial(self):
        """Notes a record the connection ended in.

        A resend of it is expected on the next connection (counted
        `resent`); one never resent counts as `cut`.
        """
        raw = self.raw
        if len(raw) >= self.HEAD and raw.startswith(self.MARK):
            head = bytes(raw[2:self.HEAD - 1])
            try:
                off, length, crc = parse_head(head)
            except ValueError:
                return
            if 0 < length <= 4096 and len(raw) < self.HEAD + length:
                self.shared['partial'][(off, length, crc)] = True

    def feed_plain(self, data, on_line, on_file, on_end, on_hello):
        self.buf += data
        while True:
            if self.file is not None:
                take = min(self.need, len(self.buf))
                if take:
                    self.file.write(self.buf[:take])
                    del self.buf[:take]
                    self.need -= take
                if self.need:
                    return
                self.file.close()
                on_file(self.file_name)
                self.file = None
                continue
            nl = self.buf.find(b'\n')
            if nl < 0:
                if len(self.buf) > 4096:  # not a line of ours: keep the tail
                    on_line(self.buf.decode('utf-8', 'replace'))
                    self.buf.clear()
                return
            line = bytes(self.buf[:nl]).decode('utf-8', 'replace').rstrip('\r')
            del self.buf[:nl + 1]
            if line.startswith('FILE '):
                parts = line.split(' ')
                if len(parts) == 3 and parts[2].isdigit():
                    self.file_name, self.need = parts[1], int(parts[2])
                    self.file = on_file(None, self.file_name)
                    continue
            if line.startswith('HELLO WLNET2'):
                on_hello(line)
                # The rest is records, for the record parser.
                self.framed = True
                self.raw += self.buf
                self.buf = bytearray()
                rest = self.unframe()
                if rest:
                    self.buf += rest
                continue
            if line.startswith('HELLO WLNET1'):
                on_hello(line)
            elif line == 'END':
                on_end()
            else:
                on_line(line)


EXIT_RE = re.compile(r'^done: exit(?: (-?\d+))?\s*$')
BEAT_RE = re.compile(r'^\[beat\] (\d+)s: (\d+) frames \(([+-]\d+)\)')
IOS_RE = re.compile(r'IOS: (.+?) for (\d+) ms')
SHOT_ENV_RE = re.compile(r'^env FFXI_GX_SHOT=(\S*)')
SHOT_OK_RE = re.compile(r'^\[gx\] frame (\d+) written')
SHOT_BAD_RE = re.compile(r'^\[gx\] frame (\d+) not read back')
DRAWS_RE = re.compile(r'\[gx\] ([\d.]+) fps: (\d+) draws')
ZONE_IN_RE = re.compile(r'^\[heap\] zone-in:')
E7D3_RE = re.compile(r"the game's error 0x7d3\b")
# A fatal line, such as mmu_wii.c's panicf: the game then exits 3.
FATAL_RE = re.compile(r'^\[\w+\] fatal: ')
LONG_IOS_MS = 2000
REFRESH_SECONDS = 15.0  # how often a provisional result.json is rewritten
# A provisional result.json older than this: its listener is gone.
STALE_SECONDS = 45.0


def analyze_log(lines):
    """What the game's log lines say, for result.json and wii_boot_check.py.

    The exit line, the beats, the shots (asked in the env line, written, not
    read back), the stalls (beats with no new frame, long IOS calls), the
    zone-ins, the draw counts and the game's 0x7d3 errors.
    """
    rep = {
        'exit_code': None,
        'beats': [],
        'asked': [],
        'timed': [],
        'written': [],
        'not_read_back': [],
        'long_ios': [],
        'zone_ins': 0,
        'draws': [],
        'draws_after_zone': [],
        'e7d3': 0,
        'loader_exit': False,
        'fatal': []
    }
    for line in lines:
        line = line.rstrip('\r\n')
        m = EXIT_RE.match(line)
        if m:
            rep['exit_code'] = int(m.group(1)) if m.group(1) is not None else 0
            continue
        if line.startswith('[exit] 3:'):
            rep['loader_exit'] = True
        if FATAL_RE.match(line):
            rep['fatal'].append(line)
            continue
        m = BEAT_RE.match(line)
        if m:
            rep['beats'].append(
                (int(m.group(1)), int(m.group(2)), int(m.group(3))))
            for mi in IOS_RE.finditer(line):
                if int(mi.group(2)) >= LONG_IOS_MS:
                    rep['long_ios'].append({
                        'beat_s': int(m.group(1)),
                        'call': mi.group(1),
                        'ms': int(mi.group(2))
                    })
            continue
        m = SHOT_ENV_RE.match(line)
        if m:
            for tok in m.group(1).split(','):
                if tok.isdigit():
                    rep['asked'].append(int(tok))
                elif tok:
                    # Not a frame number: no unreached verdict for it.
                    rep['timed'].append(tok)
            continue
        m = SHOT_OK_RE.match(line)
        if m:
            rep['written'].append(int(m.group(1)))
            continue
        m = SHOT_BAD_RE.match(line)
        if m:
            rep['not_read_back'].append(int(m.group(1)))
            continue
        if ZONE_IN_RE.match(line):
            rep['zone_ins'] += 1
        if E7D3_RE.search(line):
            rep['e7d3'] += 1
        for md in DRAWS_RE.finditer(line):
            d = int(md.group(2))
            rep['draws'].append(d)
            if rep['zone_ins']:
                rep['draws_after_zone'].append(d)
    return rep


def report_fields(rep):
    """result.json's shot and stall fields from analyze_log's answer."""
    beats = rep['beats']
    reached = max((b[1] for b in beats), default=0)
    done = set(rep['written']) | set(rep['not_read_back'])
    run = best = 0
    run_at = best_at = None
    for s, _, plus in beats:
        if plus == 0:
            if run == 0:
                run_at = s
            run += 1
            if run > best:
                best, best_at = run, run_at
        else:
            run = 0
    return {
        'shots': {
            'asked': rep['asked'],
            'timed': rep['timed'],
            'written': rep['written'],
            'not_read_back': rep['not_read_back'],
            'unreached': [
                f for f in rep['asked'] if f not in done and f > reached
            ],
            'missing': [
                f for f in rep['asked'] if f not in done and f <= reached
            ],
            'frames_reached': reached
        },
        'stall': {
            'beats': len(beats),
            'silent_beats': sum(1 for b in beats if b[2] == 0),
            'longest_silent_run': best,
            'longest_silent_run_from_s': best_at,
            'long_ios': rep['long_ios'],
            'long_ios_ms': LONG_IOS_MS
        },
    }


def write_result(out_dir, result, tries=1, wait=0.5, quiet=False):
    """Writes result.json through a temporary file and a rename.

    A reader, or a kill, never sees half of it. On Windows the rename fails
    while a reader has the file open (a boot check's --prev-run polls it), so
    a refresh is skipped (tries 1) and the final write tried again
    (tries > 1). It never raises: that would end the listener. True when
    written.
    """
    tmp = os.path.join(out_dir, 'result.json.tmp')
    why = None
    for i in range(max(1, tries)):
        try:
            with open(tmp, 'w', encoding='utf-8') as f:
                json.dump(result, f, indent=2)
            os.replace(tmp, os.path.join(out_dir, 'result.json'))
            return True
        except OSError as e:
            why = e
        if i + 1 < tries:
            time.sleep(wait)
    if not quiet:
        print(time.strftime('%H:%M:%S ') + f'result.json not written ({why})',
              flush=True)
    return False


def game_name(name):
    """A run name as the game says it in its HELLO line.

    net_stream.c's xi_net_stream_open turns characters outside
    [A-Za-z0-9._-] into _ and cuts the name to 47.
    """
    return re.sub(r'[^A-Za-z0-9._-]', '_', name or 'run')[:47]


def read_hello(sock, seconds=5.0):
    """The run name in a new connection's HELLO line, and the bytes read.

    The bytes go to the stream. The name is None when no HELLO line came in
    `seconds`.
    """
    data = bytearray()
    end = time.time() + seconds
    while b'\n' not in data and len(data) < 512 and time.time() < end:
        try:
            chunk = sock.recv(512)
        except socket.timeout:
            continue
        except OSError:
            break
        if not chunk:
            break
        data += chunk
    first = bytes(data).split(b'\n', 1)[0].decode('utf-8', 'replace').strip()
    parts = first.split(' ')
    name = parts[2] if len(parts) >= 3 and parts[0] == 'HELLO' else None
    return name, bytes(data)


def final_records(shared):
    """result.json's records.

    expected is the next offset. resent is a record that came whole after a
    prefix of itself: IOS took a prefix and the game sent the record again,
    by design, with no data lost. bad is a checksum that never came right or
    a header that was not one. cut is a record the connection ended in and
    nothing resent.
    """
    return {
        'expected': shared['expected'],
        'repeated': shared['repeated'],
        'resent': shared['resent'],
        'bad': shared['bad'] + len(shared['suspect']) + len(shared['short']),
        'cut': len(shared['partial']),
        'gaps': shared['gaps']
    }


def safe_relative(name):
    parts = [
        p for p in name.replace('\\', '/').split('/')
        if p not in ('', '.', '..')
    ]
    return os.path.join(*parts) if parts else 'unnamed'


def local_address_for(host):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect((host, 9))
        return s.getsockname()[0]
    finally:
        s.close()


def port_open(host, port, timeout=3):
    """True when something takes a connection on host:port now.

    The connection is closed at once: the loader takes a silent connection
    as a question whether it is there.
    """
    try:
        socket.create_connection((host, port), timeout=timeout).close()
        return True
    except OSError:
        return False


def wait_either(host, ports, seconds):
    """The first of `ports` that answers within `seconds`, or None."""
    end = time.time() + seconds
    while time.time() < end:
        for port in ports:
            if port_open(host, port, 2):
                return port
        time.sleep(1)
    return None


def recv_line(sock):
    """One answer line of the loader's ("" when it closed)."""
    out = bytearray()
    while not out.endswith(b'\n') and len(out) < 256:
        b = sock.recv(1)
        if not b:
            break
        out += b
    return out.decode('ascii', 'replace').strip()


def push_program(host, port, program, loader, run_args, seconds, log):
    """Sends PROGRAM, LOADER, ARGS and GO to the resident loader.

    True when it took them (platforms/wii/loader/loader.c).
    """
    with open(program, 'rb') as f:
        data = f.read()
    with open(loader, 'rb') as f:
        ldata = f.read()
    end = time.time() + seconds
    sock = None
    while sock is None and time.time() < end:
        try:
            sock = socket.create_connection((host, port), timeout=3)
        except OSError:
            time.sleep(0.5)
    if sock is None:
        log(f'the loader did not listen on port {port} in {int(seconds)} s')
        return False
    t0 = time.time()
    try:
        sock.settimeout(180)
        crc = zlib.crc32(data) & 0xFFFFFFFF
        sock.sendall(b'PROGRAM %d %08x\n' % (len(data), crc))
        answer = recv_line(sock)
        if answer == 'SEND':
            sock.sendall(data)
            answer = recv_line(sock)
            how = (f'sent ({len(data) >> 10} KB in {time.time() - t0:.1f} s; '
                   'kept on the card for the next run)')
        else:
            how = f"the card's copy ({len(data) >> 10} KB, CRC {crc:08x})"
        if answer not in ('OK', 'HAVE'):
            log(f'the loader said {answer!r} to the program')
            return False
        lcrc = zlib.crc32(ldata) & 0xFFFFFFFF
        sock.sendall(b'LOADER %d %08x\n' % (len(ldata), lcrc))
        answer = recv_line(sock)
        if answer == 'SEND':
            sock.sendall(ldata)
            answer = recv_line(sock)
        if answer not in ('OK', 'HAVE'):
            # With no GO the loader starts again and waits, as it was.
            log(f'the loader did not take its own DOL ({answer!r}): no GO '
                'sent, the run not started')
            return False
        line = b''.join(a.encode() + b'\0' for a in run_args)
        sock.sendall(b'ARGS %d\n' % len(line) + line)
        answer = recv_line(sock)
        if answer != 'OK':
            log(f'the loader did not take the arguments: {answer!r}')
            return False
        sock.sendall(b'GO\n')
        sock.settimeout(5)
        try:
            answer = recv_line(sock)
        except OSError:
            answer = None  # GO may have reached the loader: keep listening
        if answer != 'OK':
            log(f'loader did not confirm GO ({answer!r}); waiting for the '
                "application's own startup evidence")
        else:
            log('loader acknowledged GO; application startup still pending')
    except OSError as e:
        log(f'the program did not get through to the loader: {e}')
        return False
    finally:
        sock.close()
    log(f'program to the resident loader: {how}, '
        f'{len(run_args)} argument(s)')
    return True


def deliver(args, name, dol, argv, log, answered=None):
    """Puts the run onto the Wii.

    It goes through wiiload and the Homebrew Channel, or with --loader
    through the resident loader, which the Homebrew Channel starts first
    when it is not waiting yet. `answered` is the port wait_either just
    found open, if any. Returns '' or why it failed.
    """
    env = dict(os.environ, WIILOAD='tcp:' + args.wii)
    printable = ' '.join(
        shlex.quote(a)
        for a in argv
        if not a.startswith(('crashkey=', 'logkey=')))
    if not args.loader:
        log(f'{name}: wiiload {dol} {printable}')
        load = subprocess.run([args.wiiload, dol] + argv,
                              env=env,
                              capture_output=True,
                              text=True,
                              check=False)
        if load.returncode == 0:
            return ''
        return 'wiiload failed: ' + (load.stderr or load.stdout).strip()[:200]
    # Probe the loader a few times on flaky Wi-Fi. A miss would send
    # wiiload to a Homebrew Channel that is not running while the loader
    # holds the console.
    at_loader = answered == args.loader_port
    if answered is None:
        for _ in range(3):
            if port_open(args.wii, args.loader_port):
                at_loader = True
                break
            time.sleep(1)
    if (not at_loader and answered != args.hbc_port and
            not port_open(args.wii, args.hbc_port)):
        return (f'neither the loader (port {args.loader_port}) nor the '
                f'Homebrew Channel (port {args.hbc_port}) answers')
    if at_loader:
        log(f'{name}: the resident loader waits on port {args.loader_port} '
            '(no Homebrew Channel)')
    else:
        log(f'{name}: wiiload {args.loader} --program=net:{args.loader_port} '
            '(the Homebrew Channel starts the resident loader)')
        load = subprocess.run(
            [args.wiiload, args.loader, f'--program=net:{args.loader_port}'] +
            (['--card-log'] if args.card_log else []),
            env=env,
            capture_output=True,
            text=True,
            check=False)
        if load.returncode != 0:
            return ('wiiload of the loader failed: ' +
                    (load.stderr or load.stdout).strip()[:200])
    if args.card_log and wait_either(args.wii, (args.loader_port + 1,),
                                     args.connect_timeout) is None:
        return ("the resident loader's card-log port did not answer; start "
                'it with --card-log')
    log(f'{name}: {dol} {printable}')
    if not push_program(args.wii, args.loader_port, dol, args.loader, argv,
                        args.connect_timeout, log):
        return 'the program did not reach the resident loader'
    return ''


def run_argv(args, name, options):
    """net= and run= for the program, then the run's options."""
    if args.mode == 'listen':
        pc = args.pc_ip or local_address_for(args.wii)
        net = f'net={pc}:{args.port}'
    else:
        net = f'net=listen:{args.port}'
    return [net, 'run=' + name] + options


def arm_crash(out_dir):
    """A key for this delivery, shared with a split receiver by the folder."""
    os.makedirs(out_dir, exist_ok=True)
    key = os.urandom(16)
    fd = os.open(os.path.join(out_dir, 'exception.key'),
                 os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, 'wb') as f:
        f.write(key)
    return 'crashkey=' + key.hex()


def arm_card_log(out_dir):
    os.makedirs(out_dir, exist_ok=True)
    key = os.urandom(16).hex()
    fd = os.open(os.path.join(out_dir, 'card-log.key'),
                 os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, 'w', encoding='ascii') as f:
        f.write(key)
    return 'logkey=' + key


CARD_LOG_LIMIT = 16 * 1024 * 1024


def write_card_log(path, content):
    with tempfile.NamedTemporaryFile(dir=os.path.dirname(path),
                                     prefix='card-log-',
                                     delete=False) as f:
        name = f.name
    try:
        with open(name, 'wb') as f:
            f.write(content)
        os.replace(name, path)
    finally:
        if os.path.exists(name):
            os.unlink(name)


def read_partial(partial, marker_line):
    """A saved partial readback: ((size, crc), its bytes), or (None, b'')."""
    try:
        with open(partial, 'rb') as state:
            progress = re.fullmatch(
                rb'([1-9][0-9]{0,7}) ([0-9a-f]{8}) ([0-9a-f]{8})\n',
                state.readline(72))
            if progress and int(progress[1]) <= CARD_LOG_LIMIT:
                total = int(progress[1])
                prefix = state.read(total)
                if (prefix.startswith(marker_line + b'\n') and
                        len(prefix) < total and
                        zlib.crc32(prefix) == int(progress[3], 16)):
                    return (total, int(progress[2], 16)), prefix
    except OSError:
        pass
    return None, b''


def recover_card_log(host, port, out_dir, seconds):
    """Pulls the Wii's card log, apart from the live stream.

    Both captures are kept. A readback cut short is saved and resumed next
    time.
    """
    try:
        with open(os.path.join(out_dir, 'card-log.key'), 'rb') as f:
            key = f.read(33)
    except FileNotFoundError:
        return {'status': 'unarmed'}
    if not re.fullmatch(rb'[0-9a-f]{32}', key):
        return {'status': 'invalid-key'}
    deadline = time.monotonic() + seconds
    reason = 'loader did not offer a log'
    partial = os.path.join(out_dir, 'card-log.partial')
    marker_line = b'[card log] start ' + key
    identity, prefix = read_partial(partial, marker_line)
    wire = bytearray(prefix)
    resumed_from = len(wire)

    def left():
        return max(0.01, deadline - time.monotonic())

    while time.monotonic() < deadline:
        try:
            with socket.create_connection((host, port),
                                          timeout=min(3, left())) as sock:
                sock.settimeout(min(8, left()))
                sock.sendall(key + b'\n%08x\n' % len(wire))
                with sock.makefile('rb') as source:
                    head = source.readline(72)
                    if head == b'NO LOG\n':
                        return {'status': 'no-matching-log'}
                    match = re.fullmatch(
                        rb'LOG3 ([1-9][0-9]{0,7}) ([0-9a-f]{8})\n', head)
                    if not match or int(match[1]) > CARD_LOG_LIMIT:
                        raise ValueError('invalid loader response')
                    size, crc = int(match[1]), int(match[2], 16)
                    if identity is not None and identity != (size, crc):
                        return {'status': 'changed-log'}
                    identity = (size, crc)
                    records = Stream(sock, {'expected': len(wire)}, strict=True)
                    while len(wire) < size and time.monotonic() < deadline:
                        sock.settimeout(min(8, left()))
                        chunk = source.read1(16384)
                        if not chunk:
                            break
                        records.raw.extend(chunk)
                        verified = records.unframe()
                        if len(verified) > size - len(wire):
                            return {'status': 'bad-log-length'}
                        wire.extend(verified)
                        if records.gap:
                            break
                    if len(wire) != size:
                        raise ValueError('incomplete log transfer')
                    if zlib.crc32(wire) != crc:
                        return {'status': 'bad-log-checksum'}
                    sock_send(sock, b'ACK\n')
            marker, _, body = wire.partition(b'\n')
            if marker != marker_line:
                return {'status': 'wrong-run'}
            footer = re.search(
                rb'^\[card log\] exit (-?\d+), dropped (\d+)\n\Z', body, re.M)
            exits = re.findall(rb'^done: exit (-?\d+)\r?$', body, re.M)
            exit_code = int(footer[1]) if footer else None
            dropped = int(footer[2]) if footer else None
            complete = (footer is not None and exits == [footer[1]] and
                        dropped == 0)
            # The log people share must not carry the run's access key.
            write_card_log(os.path.join(out_dir, 'card.log'), body)
            try:
                os.unlink(partial)
            except OSError:
                pass
            return {
                'status': 'complete' if complete else 'incomplete',
                'file': 'card.log',
                'exit_code': exit_code,
                'dropped': dropped,
                'bytes': len(body),
                'sha256': hashlib.sha256(body).hexdigest(),
                'wire_bytes': size,
                'wire_crc32': f'{crc:08x}',
                'resumed_from': resumed_from
            }
        except (OSError, ValueError) as error:
            reason = str(error)
        time.sleep(min(0.5, max(0, deadline - time.monotonic())))
    if (identity and resumed_from < len(wire) < identity[0] and
            wire.startswith(marker_line + b'\n')):
        try:
            header = b'%d %08x %08x\n' % (*identity, zlib.crc32(wire))
            write_card_log(partial, header + wire)
        except OSError as error:
            reason = 'could not save partial readback: ' + str(error)
    return {
        'status': 'unavailable',
        'reason': reason,
        'verified_bytes': len(wire),
        'total_bytes': identity[0] if identity else None
    }


EXCEPTION_NAMES = {
    1: 'reset',
    2: 'machine check',
    3: 'DSI',
    4: 'ISI',
    5: 'IRQ',
    6: 'alignment',
    7: 'program',
    8: 'FPU',
    9: 'decrementer',
    12: 'system call',
    13: 'trace',
    15: 'performance monitor',
    19: 'breakpoint'
}


def decode_crash(packet, key):
    """The crash record as text (platforms/wii/loader/crash_record.h).

    Only a complete answer for this delivery is read.
    """
    if len(packet) != 252 or packet[:20] != b'XCR1' + key:
        return None
    words = struct.unpack_from('>58I', packet, 20)
    exid, pc, lr, msr, cr, ctr, xer, dar, dsisr = words[:9]
    count = words[41]
    if count > 16:
        return None
    what = EXCEPTION_NAMES.get(exid, 'CPU')
    lines = [
        f'*** CRASH: {what} exception ({exid}) '
        f'at {pc:08x}',
        f'lr {lr:08x} msr {msr:08x} cr {cr:08x} ctr {ctr:08x} xer {xer:08x} '
        f'dar {dar:08x} dsisr {dsisr:08x}'
    ]
    for i in range(0, 32, 4):
        lines.append(f'r{i:<2d} ' +
                     ' '.join(f'{v:08x}' for v in words[9 + i:13 + i]))
    lines.append('callers: ' +
                 ' '.join(f'{v:08x}' for v in words[42:42 + count]))
    return '\n'.join(lines) + '\n'


def recover_crash(host, port, out_dir, seconds):
    """Asks the loader for the crash record over UDP, read only.

    Old loaders ignore the question, and TCP delivery stays apart.
    """
    try:
        with open(os.path.join(out_dir, 'exception.key'), 'rb') as f:
            key = f.read(17)
    except FileNotFoundError:
        return None
    if len(key) != 16:
        return None
    until = time.monotonic() + seconds
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        while time.monotonic() < until:
            sock.settimeout(max(0.01, min(1.0, until - time.monotonic())))
            try:
                sock.connect((host, port))
                sock.send(b'XCR1' + key)
                text = decode_crash(sock.recv(1024), key)
            except OSError:
                text = None
            if text:
                path = os.path.join(out_dir, 'exception.txt')
                # A manual recovery and the stream's listener may both get
                # the same report at once.
                with tempfile.NamedTemporaryFile(dir=out_dir,
                                                 prefix='exception-',
                                                 suffix='.tmp',
                                                 mode='w',
                                                 encoding='ascii',
                                                 delete=False) as tmp:
                    tmp.write(text)
                try:
                    os.replace(tmp.name, path)
                finally:
                    if os.path.exists(tmp.name):
                        os.unlink(tmp.name)
                return text.splitlines()[0]
            time.sleep(min(0.5, max(0, until - time.monotonic())))
    return None


def open_listener(args):
    """The listen mode's socket, bound and listening (OSError if not)."""
    listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    # Windows' SO_REUSEADDR lets a second listener bind a port the first
    # still holds, and the first then takes the program's connections. An
    # exclusive port makes the second fail instead.
    if hasattr(socket, 'SO_EXCLUSIVEADDRUSE'):
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
    else:
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        listener.bind((args.listen_addr, args.port))
        listener.listen(1)
    except OSError:
        listener.close()
        raise
    return listener


def connect(args, listener):
    """The program's first connection, or None after --connect-timeout."""
    sock = None
    deadline = time.time() + args.connect_timeout
    while sock is None and time.time() < deadline:
        try:
            if listener is not None:
                listener.settimeout(1)
                sock, _ = listener.accept()
            else:
                sock = socket.create_connection((args.wii, args.port),
                                                timeout=2)
        except OSError:
            time.sleep(0.5 if listener is None else 0)
    return sock


class Run:
    """One run's connection, from the first byte to its verdict."""

    def __init__(self, args, name, out_dir, result, t0, listener, sock):
        self.args, self.name, self.out_dir = args, name, out_dir
        self.result, self.t0 = result, t0
        self.listener, self.sock = listener, sock
        self.files_dir = os.path.join(out_dir, 'files')
        self.fail_re = re.compile(args.fail) if args.fail else None
        self.end_re = re.compile(args.end) if args.end else None
        self.log_path = os.path.join(out_dir, 'log.txt')
        self.log_file = None
        self.raw_file = None
        self.state = {
            'end': False,
            'fail_at': None,
            'reason': '',
            'quit_at': None,
            'last': time.time(),
            'exit_at': None,
            'exit_code': None,
            'hello': None
        }
        self.last_write = 0.0
        self.shared = {}
        self.stream = Stream(sock, self.shared)
        self.pre = b''  # bytes read with a reconnection's HELLO line

    def refresh(self, force=False):
        """Rewrites the provisional result.json every REFRESH_SECONDS.

        Its age says whether this listener is alive. A failed write is tried
        again on the next call.
        """
        now = time.time()
        if force or now - self.last_write > REFRESH_SECONDS:
            if write_result(self.out_dir,
                            dict(self.result, seconds=round(now - self.t0, 1)),
                            quiet=not force):
                self.last_write = now

    def on_line(self, line):
        state = self.state
        self.result['lines'] += 1
        self.log_file.write(line + '\n')
        if self.args.echo:
            print('  ' + line, flush=True)
        if (self.fail_re is not None and state['fail_at'] is None and
                self.fail_re.search(line)):
            state['fail_at'] = time.time()
            state['reason'] = 'failure pattern: ' + line[:160]
        if (self.end_re is not None and not state['end'] and
                self.end_re.search(line)):
            state['end'] = True
            state['end_how'] = 'end-pattern'
            state['reason'] = 'end pattern: ' + line[:160]
        m = EXIT_RE.match(line.rstrip('\r'))
        if m and state['exit_at'] is None:
            # The game's last word: the run is over whether or not END and
            # the last burst get here.
            state['exit_at'] = time.time()
            state['exit_code'] = (int(m.group(1))
                                  if m.group(1) is not None else 0)
            state['end'] = True
            # Also when --end matched it first: the exit line is stricter.
            state['end_how'] = 'exit-line'
            if state['exit_code']:
                if state['fail_at'] is None:
                    state['reason'] = f"exit {state['exit_code']}: {line[:80]}"
            elif (not state['reason'] or
                  state['reason'].startswith('end pattern')):
                state['reason'] = 'exit line: ' + line[:80]

    def on_file(self, done, name=None):
        if done is not None:  # a file finished
            self.result['files'].append(done)
            return None
        path = os.path.join(self.files_dir, safe_relative(name))
        os.makedirs(os.path.dirname(path), exist_ok=True)
        return open(path, 'wb')  # pylint: disable=consider-using-with

    def on_end(self):
        state = self.state
        if self.stream.framed:
            sock_send(self.sock, b'ACK\n')
        state['end'] = True
        state['end_how'] = 'END'  # the stricter fact: wins over the exit line
        if not state['reason'] or state['reason'].startswith(
            ('exit line', 'end pattern')):
            state['reason'] = 'END'
        state['got_end'] = True

    def on_hello(self, hello):
        self.log_file.write('# ' + hello + '\n')
        parts = hello.split(' ')
        if self.state['hello'] is None and len(parts) >= 3:
            self.state['hello'] = parts[2]

    def feed(self, data):
        self.stream.feed(data, self.on_line, self.on_file, self.on_end,
                         self.on_hello)

    def take_pre(self):
        """Feeds the bytes read with a reconnection's HELLO line."""
        data, self.pre = self.pre, b''
        if data:
            self.raw_file.write(data)
            self.feed(data)

    def verdict(self, ended):
        """A failure line, a silence or the time limit outrank END."""
        state = self.state
        if state['fail_at'] is not None:
            return 'failed'
        if state['exit_code']:
            # Only 0 is a clean end: 3 is a fatal error's, 1 the pager test's.
            return 'failed'
        if state.get('idle'):
            return 'idle'
        if state.get('timeout'):
            return 'timeout'
        return 'ok' if ended else 'lost'

    def drain(self, again):
        """Reads what the old socket still has queued; False on END."""
        for _ in range(128):
            try:
                ready, _, _ = select.select([self.sock], [], [], 0)
                data = self.sock.recv(65536) if ready else b''
            except OSError:
                break
            if not data:
                break
            self.raw_file.write(data)
            self.feed(data)
            if self.state.get('got_end'):
                again.close()
                return False
        return True

    def reconnect(self, again, old_open):
        """Follows the program's new connection, or refuses another run's.

        A listener left over from an earlier run can get the next run's
        connection. The name is compared with the first connection's HELLO,
        else with this run's name as the game cleans it. True when taken.
        """
        name, first = read_hello(again, self.args.hello_wait)
        if name is not None and name not in (self.state['hello'],
                                             game_name(self.name)):
            result = self.result
            result['refused_reconnects'] = result.get('refused_reconnects',
                                                      0) + 1
            result.setdefault('refused_names', []).append(name[:40])
            self.log_file.write(f'# refused a connection for run '
                                f'{name[:40]!r} (this is {self.name!r})\n')
            print(time.strftime('%H:%M:%S ') +
                  f'refused a connection for run {name[:40]!r} (this run is '
                  f'{self.name!r})',
                  flush=True)
            try:
                again.close()
            except OSError:
                pass
            return False
        if old_open and self.args.drain_replaced and not self.drain(again):
            return False
        self.stream.note_partial()
        if old_open:
            # The old connection is still open: the game gave it up.
            self.result['closes'].append('replaced')
        self.sock = switch_to(again, self.sock, self.stream, self.result,
                              self.log_file)
        self.stream = Stream(self.sock, self.shared)
        self.pre = first
        self.state['last'] = time.time()
        return True

    def send_quit(self, now):
        sock_send(self.sock, b'QUIT\n')
        self.state['quit_at'] = now

    def step_timers(self, now, start):
        """QUIT on a failure, an end, a silence or the time limit.

        Returns the status when the run is over, else None.
        """
        args, state = self.args, self.state
        if state.get('got_end'):
            return self.verdict(True)
        if (state['exit_at'] is not None and
                now - state['exit_at'] > args.exit_grace):
            # The exit line is the end; END and the last burst had their
            # grace.
            return self.verdict(True)
        if (state['fail_at'] is not None and state['quit_at'] is None and
                now - state['fail_at'] >= args.fail_grace):
            self.send_quit(now)
        if (state['end'] and state['exit_at'] is None and
                state['quit_at'] is None and not state.get('got_end') and
                now - state['last'] > args.end_grace):
            self.send_quit(now)
        if state['quit_at'] is None and now - state['last'] > args.idle:
            state['reason'] = f'idle for {int(args.idle)} s'
            state['idle'] = True
            self.send_quit(now)
        if (state['quit_at'] is None and args.seconds and
                now - start > args.seconds):
            state['reason'] = f'time limit {int(args.seconds)} s'
            state['timeout'] = True
            self.send_quit(now)
        if (state['quit_at'] is not None and
                now - state['quit_at'] > args.quit_wait):
            return self.verdict(state['end'])
        return None

    def wait_reconnect(self):
        """After a close in listen mode, waits for the program to come back.

        Not when the run has ended (END or the exit line) or QUIT went out.
        True when it connected again.
        """
        if (self.listener is None or self.state['end'] or
                self.state['quit_at'] is not None):
            return False
        waited = time.time()
        while time.time() - waited < min(self.args.idle, 60):
            self.refresh()
            again = accept_now(self.listener, 1.0)
            if again is not None and self.reconnect(again, False):
                return True
        return False

    def follow(self):
        """Reads the connections until the run is over; its status."""
        start = time.time()
        while True:
            now = time.time()
            self.refresh()
            status = self.step_timers(now, start)
            if status is not None:
                return status
            # The program's stream gives a socket up after a send stalls
            # 10 s and connects again with the lines since still in its ring
            # (net_stream.c): the new one is followed from here.
            if self.listener is not None:
                again = accept_now(self.listener)
                if again is not None:
                    if self.reconnect(again, True):
                        self.take_pre()
                    continue
            closed = None
            try:
                data = self.sock.recv(65536)
                if data:
                    self.raw_file.write(data)
            except socket.timeout:
                continue
            except (ConnectionResetError, ConnectionAbortedError):
                data, closed = b'', 'reset'
            except OSError:
                data, closed = b'', 'error'
            if not data:
                closed = closed or 'fin'
                self.result['closes'].append(closed)
                self.result['close'] = closed
                if self.wait_reconnect():
                    self.take_pre()
                    continue
                status = self.verdict(self.state['end'])
                if status == 'lost':
                    self.state['reason'] = 'the connection closed with no END'
                return status
            self.state['last'] = time.time()
            self.feed(data)

    def go(self):
        result, state = self.result, self.state
        # Line-buffered, so the log can be read while the run goes on.
        # pylint: disable=consider-using-with
        self.log_file = open(self.log_path,
                             'w',
                             encoding='utf-8',
                             errors='replace',
                             buffering=1)
        # Every byte as it came, the connections one after another.
        # Unbuffered: a killed listener leaves what it had.
        self.raw_file = open(os.path.join(self.out_dir, 'raw.bin'),
                             'wb',
                             buffering=0)
        # pylint: enable=consider-using-with
        result['status'] = 'running'
        result['reason'] = ('provisional: the run is going on (or the '
                            'listener was stopped before its end)')
        result['close'] = None
        result['closes'] = []
        self.refresh(True)
        status = self.follow()
        if result['close'] is None:
            # We stopped following first, the connection still open.
            result['close'] = 'ours'
        self.stream.note_partial()
        self.log_file.close()
        self.raw_file.close()
        if self.stream.file is not None:
            self.stream.file.close()
            result['files'].append(self.stream.file_name + ' (cut)')
        if self.shared.get('expected'):
            result['records'] = final_records(self.shared)
        result['status'] = status
        result['reason'] = state['reason']
        if state['end']:
            result['end'] = ('END'
                             if state.get('got_end') else state.get('end_how'))
        else:
            result['end'] = None
        result['exit_code'] = state['exit_code']
        if state['hello'] is not None:
            result['hello'] = state['hello']
        try:
            with open(self.log_path, encoding='utf-8', errors='replace') as f:
                result.update(report_fields(analyze_log(f)))
        except OSError:
            pass
        return self.sock


def run_one(args, name, dol, options, log):
    out_dir = os.path.join(args.out, name)
    os.makedirs(os.path.join(out_dir, 'files'), exist_ok=True)
    listener = None
    if args.mode == 'listen':
        try:
            listener = open_listener(args)
        except OSError as e:
            # Another listener holds the port, most often a left-over one:
            # said in result.json, not a traceback.
            result = {
                'name': name,
                'dol': dol,
                'args': [],
                'status': 'error',
                'seconds': 0.0,
                'lines': 0,
                'files': [],
                'connect_seconds': None,
                'reason': f'could not listen on port {args.port}: {e}'
            }
            write_result(out_dir, result, tries=10)
            return result
    argv = run_argv(args, name, options)
    t0 = time.time()
    result = {
        'name': name,
        'dol': dol,
        'args': argv,
        'status': 'error',
        'reason': '',
        'seconds': 0.0,
        'lines': 0,
        'files': [],
        'connect_seconds': None
    }
    if not args.no_load:
        if args.crash_log or args.card_log:
            try:
                if args.crash_log:
                    argv = argv + [arm_crash(out_dir)]
                if args.card_log:
                    argv = argv + [arm_card_log(out_dir)]
            except FileExistsError:
                if listener is not None:
                    listener.close()
                result['reason'] = ('a recovery key already exists: choose a '
                                    'fresh run name')
                # The earlier run's result and recovery key stay as they are.
                return result
        why = deliver(args, name, dol, argv, log)
        if why:
            result['reason'] = why
            return finish(args, out_dir, result, t0, listener, None)

    sock = connect(args, listener)
    if sock is None:
        result['reason'] = ('no connection from the program in '
                            f'{int(args.connect_timeout)} s')
        return finish(args, out_dir, result, t0, listener, None)
    result['connect_seconds'] = round(time.time() - t0, 1)
    sock.settimeout(1.0)
    sock = Run(args, name, out_dir, result, t0, listener, sock).go()
    return finish(args, out_dir, result, t0, listener, sock)


REBUILD_QUIET_SECONDS = 60.0


def rebuild_result(folder, force=False):
    """result.json, marked `rebuilt`, from a run folder's log.txt and raw.bin.

    For a folder with none: its listener was stopped first. A folder with a
    result.json is left alone unless it is provisional (status `running`)
    and its files have not changed for REBUILD_QUIET_SECONDS, or `force`.
    Its listener may still be going, and a rebuilt status would let a boot
    check's --prev-run go on too early. Returns the result written, None
    when the folder is left alone, or {"status": "no-log"} when it has no
    log.txt.
    """
    log_path = os.path.join(folder, 'log.txt')
    rpath = os.path.join(folder, 'result.json')
    if not os.path.exists(log_path):
        return {'status': 'no-log'}
    if os.path.exists(rpath) and not force:
        try:
            with open(rpath, encoding='utf-8') as f:
                old = json.load(f)
        except (OSError, ValueError):
            old = {'status': 'running'}
        if old.get('status') != 'running':
            return None
        newest = 0.0
        for n in ('log.txt', 'raw.bin', 'result.json'):
            try:
                newest = max(newest, os.path.getmtime(os.path.join(folder, n)))
            except OSError:
                pass
        if time.time() - newest < REBUILD_QUIET_SECONDS:
            return None
    with open(log_path, encoding='utf-8', errors='replace') as f:
        lines = [ln.rstrip('\n') for ln in f]
    game = [ln for ln in lines if not ln.startswith('# ')]
    rep = analyze_log(lines)
    shared = {}
    closes = 0
    raw_path = os.path.join(folder, 'raw.bin')
    if os.path.exists(raw_path):
        with open(raw_path, 'rb') as f:
            raw = f.read()
        # The connections one after another, each from its HELLO line.
        cuts = [m.start() for m in re.finditer(rb'HELLO WLNET', raw)] or [0]
        if cuts[0] != 0:
            cuts.insert(0, 0)
        for i, c in enumerate(cuts):
            piece = raw[c:(cuts[i + 1] if i + 1 < len(cuts) else len(raw))]
            st = Stream(None, shared)
            st.feed(piece,
                    lambda _l: None,
                    lambda done, n=None: (io.BytesIO()
                                          if done is None else None),
                    lambda: None,
                    lambda _h: None)
            st.note_partial()
            closes += 1
    fail = re.search(DEFAULT_FAIL, '\n'.join(game))
    if fail:
        status, reason = 'failed', 'failure pattern: ' + fail.group(0)[:160]
    elif rep['exit_code']:
        status = 'failed'
        reason = f"rebuilt: exit {rep['exit_code']} (the game's exit line)"
    elif rep['exit_code'] is not None:
        status = 'ok'
        reason = "rebuilt: the game's exit line (END not checked)"
    else:
        status, reason = 'lost', 'rebuilt: no exit line in the log'
    files_dir = os.path.join(folder, 'files')
    files = []
    for root, _, names in os.walk(files_dir):
        for n in names:
            files.append(
                os.path.relpath(os.path.join(root, n),
                                files_dir).replace(os.sep, '/'))
    result = {
        'name': os.path.basename(os.path.normpath(folder)),
        'status': status,
        'reason': reason,
        'rebuilt': True,
        'end': 'exit-line' if rep['exit_code'] is not None else None,
        'exit_code': rep['exit_code'],
        'close': None,
        'seconds': None,
        'lines': len(game),
        'files': sorted(files),
        'connect_seconds': None,
        'reconnects': max(0, closes - 1)
    }
    if shared.get('expected'):
        result['records'] = final_records(shared)
    result.update(report_fields(rep))
    write_result(folder, result, tries=10)
    return result


def accept_now(listener, wait=0.0):
    """A waiting connection on the listener, or None."""
    try:
        listener.settimeout(wait)
        c, _ = listener.accept()
        c.settimeout(1.0)
        return c
    except (socket.timeout, BlockingIOError, OSError):
        return None


def switch_to(new, old, stream, result, log_file):
    """Follows the new connection: the old one closed, its file cut."""
    try:
        old.close()
    except OSError:
        pass
    if stream.file is not None:
        stream.file.close()
        result['files'].append(stream.file_name + ' (cut)')
    result['reconnects'] = result.get('reconnects', 0) + 1
    log_file.write(f"# connected again ({result['reconnects']})\n")
    print(time.strftime('%H:%M:%S ') + 'the program connected again',
          flush=True)
    return new


def sock_send(sock, data):
    try:
        sock.sendall(data)
    except OSError:
        pass


def finish(args, out_dir, result, t0, listener, sock):
    if sock is not None:
        try:
            sock.close()
        except OSError:
            pass
    if listener is not None:
        listener.close()
    if args.crash_log and result['status'] != 'ok':
        reason = recover_crash(args.wii, args.loader_port, out_dir,
                               args.crash_wait)
        if reason:
            result.update(status='failed',
                          reason=reason,
                          exception='exception.txt')
    result['seconds'] = round(time.time() - t0, 1)
    if args.card_log:
        records = result.get('records', {})
        intact = (result['status'] == 'ok' and result.get('end') == 'END' and
                  result.get('exit_code') == 0 and
                  result.get('hello') == game_name(result['name']) and
                  records.get('expected') and
                  not any(records.get(k) for k in ('bad', 'cut', 'gaps')))
        if intact:
            result['card_log'] = {'status': 'not-needed'}
        else:
            result['card_log'] = recover_card_log(args.wii,
                                                  args.loader_port + 1, out_dir,
                                                  args.card_log_wait)
    write_result(out_dir, result, tries=20)
    return result


def parse_runs(path):
    runs = []
    base = os.path.dirname(os.path.abspath(path))
    with open(path, encoding='utf-8') as f:
        for no, line in enumerate(f, 1):
            parts = shlex.split(line, comments=True)
            if not parts:
                continue
            if len(parts) < 2:
                sys.exit(f'{path}:{no}: a run is `name dol [option ...]`')
            dol = (parts[1] if os.path.isabs(parts[1]) else os.path.join(
                base, parts[1]))
            runs.append((parts[0], dol, parts[2:]))
    return runs


def default_wiiload():
    """WIILOAD_BIN, else devkitPro's, else the first on the PATH.

    devkitPro is DEVKITPRO, setup_wii_toolchain.py's ~/devkitpro-wii, or a
    copy in /opt.
    """
    if os.environ.get('WIILOAD_BIN'):
        return os.environ['WIILOAD_BIN']
    roots = [os.environ['DEVKITPRO']] if os.environ.get('DEVKITPRO') else []
    roots.append(os.path.expanduser('~/devkitpro-wii'))
    for path in [os.path.join(r, 'tools/bin/wiiload') for r in roots] + sorted(
            glob.glob('/opt/devkitpro*/tools/bin/wiiload')):
        if os.path.exists(path):
            return path
    return shutil.which('wiiload') or '/opt/devkitpro/tools/bin/wiiload'


def parse_args(argv):
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    add = ap.add_argument
    add('--wii', help="the Wii's IP address")
    add('--rebuild-result',
        action='append',
        metavar='RUN_FOLDER',
        default=[],
        help='write result.json (marked rebuilt) for a run folder that has '
        'none, from its log.txt and raw.bin; repeatable; nothing is sent '
        'or listened to')
    add('--force-rebuild',
        action='store_true',
        help='--rebuild-result: replace any result.json, even a provisional '
        'one that changed just now')
    add('--out', default='netruns', help='output folder (default ./netruns)')
    add('--dol', help='the DOL of a single run')
    add('--name', help="its name (default: the DOL's file name)")
    add('--arg',
        action='append',
        default=[],
        help='an option for the run (repeatable)')
    add('--runs', help='a file of runs: name dol option ...')
    add('--mode', choices=('dial', 'listen'), default='dial')
    add('--port', type=int, default=7777)
    add('--pc-ip', help='listen mode: the address the Wii reaches this PC at')
    add('--listen-addr',
        default='0.0.0.0',
        help='listen mode: the address to bind')
    add('--wiiload', default=default_wiiload())
    add('--no-load',
        action='store_true',
        help='do not run wiiload (the program is already started)')
    add('--fail',
        default=DEFAULT_FAIL,
        help="regex of a log line that fails the run ('' for none)")
    add('--fail-grace',
        type=float,
        default=15.0,
        help='seconds of log after a failure line before QUIT')
    add('--end',
        default='',
        help='regex of a log line that ends the run (besides END)')
    add('--end-grace',
        type=float,
        default=10.0,
        help="seconds after --end's line before QUIT")
    add('--idle',
        type=float,
        default=120.0,
        help='seconds without a byte before QUIT')
    add('--seconds',
        type=float,
        default=0.0,
        help='time limit of a run (0: none)')
    add('--connect-timeout', type=float, default=90.0)
    add('--exit-grace',
        type=float,
        default=6.0,
        help="seconds after the game's `done: exit` line for END and the "
        'last burst before the run ends ok')
    add('--hello-wait',
        type=float,
        default=5.0,
        help='seconds a reconnection has to say its HELLO line (one naming '
        'another run is refused)')
    add('--drain-replaced',
        action='store_true',
        help='read queued log data from a previous socket before switching '
        'to a valid reconnect')
    add('--quit-wait',
        type=float,
        default=30.0,
        help='seconds to wait for END after QUIT')
    add('--hbc-port', type=int, default=HBC_PORT)
    add('--back-timeout',
        type=float,
        default=90.0,
        help='seconds for the Homebrew Channel to be back')
    add('--no-wait-back', action='store_true')
    add('--echo', action='store_true', help='print the log as it comes')
    add('--loader',
        help="the resident loader's DOL (build/wii/xi-loader.dol): runs go "
        'to it, not wiiload')
    add('--loader-port',
        type=int,
        default=7779,
        help='the port the resident loader waits on (7779)')
    add('--crash-log',
        action='store_true',
        help='capture CPU exceptions on return to the resident loader; a '
        'split sender and receiver use the same --out and --name')
    add('--crash-wait',
        type=float,
        default=90,
        help='seconds to wait for exception recovery after an incomplete '
        'run (default 90)')
    add('--recover-crash',
        metavar='RUN_FOLDER',
        help="retrieve a previous --crash-log run's exception.txt before "
        'starting another program')
    add('--card-log',
        action='store_true',
        help='arm and recover the marked SD host64.log apart from the live '
        'stream')
    add('--card-log-wait',
        type=float,
        default=45,
        help='seconds allowed to reach the returned loader and read its '
        'marked log')
    add('--recover-log',
        metavar='RUN_FOLDER',
        help="recover a prior run's marked SD log while the loader waits")
    add('--send-only',
        action='store_true',
        help='deliver each run (wiiload or --loader) and nothing else: the '
        "log stream is a listener's own")
    return ap, ap.parse_args(argv)


def rebuild_all(args):
    worst = 0
    for folder in args.rebuild_result:
        res = rebuild_result(folder, args.force_rebuild)
        if res is not None and res['status'] == 'no-log':
            worst = 1
            print(f'{folder}: no log.txt, nothing rebuilt')
            continue
        if res is None:
            print(f'{folder}: has a result.json (finished, or provisional '
                  f'and changed in the last {int(REBUILD_QUIET_SECONDS)} s: '
                  'its listener may be going; --force-rebuild), left alone')
        else:
            print(f"{folder}: result.json rebuilt: {res['status']}, "
                  f"{res['lines']} lines")
    return worst


def send_only(ap, args, runs, log):
    """Delivers one run and nothing else; nothing is bound or listened to.

    One run a call: the next could only go once the first has ended, which
    this mode does not see.
    """
    if len(runs) > 1:
        ap.error(f'--send-only delivers one run a call (--runs has '
                 f'{len(runs)})')
    worst = 0
    for name, dol, options in runs:
        ports = ((args.loader_port, args.hbc_port) if args.loader else
                 (args.hbc_port,))
        answered = wait_either(args.wii, ports, args.back_timeout)
        if answered is None:
            log(f'{name}: nothing answers at {args.wii} on '
                f"{'/'.join(str(p) for p in ports)}: is the Wii in the "
                'Homebrew Channel or the loader? (Reset)')
            return 2
        argv = run_argv(args, name, options)
        if args.crash_log or args.card_log:
            try:
                out_dir = os.path.join(args.out, name)
                if args.crash_log:
                    argv.append(arm_crash(out_dir))
                if args.card_log:
                    argv.append(arm_card_log(out_dir))
            except FileExistsError:
                log(f'{name}: a recovery key already exists: choose a fresh '
                    'run name')
                return 1
        why = deliver(args, name, dol, argv, log, answered)
        log(f'{name}: ' + ('delivered' if not why else 'not delivered: ' + why))
        worst = worst or (1 if why else 0)
    return worst


def main(argv=None):
    ap, args = parse_args(argv)
    if args.rebuild_result:
        return rebuild_all(args)
    if not args.wii:
        ap.error('--wii is required')
    if args.recover_crash:
        reason = recover_crash(args.wii, args.loader_port, args.recover_crash,
                               args.crash_wait)
        print(reason or 'No matching exception report received')
        return 0 if reason else 1
    if (args.card_log or args.recover_log) and not 0 < args.loader_port < 65535:
        ap.error('the card log uses the TCP port after --loader-port')
    if args.recover_log:
        caught = recover_card_log(args.wii, args.loader_port + 1,
                                  args.recover_log, args.card_log_wait)
        if 'file' in caught:
            write_card_log(os.path.join(args.recover_log, 'card-log.json'),
                           (json.dumps(caught, indent=2) + '\n').encode())
        print(json.dumps(caught), flush=True)
        ok = caught['status'] == 'complete' and caught['exit_code'] == 0
        return 0 if ok else 1
    if args.card_log and not (args.loader or args.no_load):
        ap.error('--card-log needs --loader (or --no-load on a split listener)')
    if args.crash_log and not (args.loader or args.no_load):
        ap.error('--crash-log needs --loader (or --no-load on a split '
                 'listener)')
    if bool(args.dol) == bool(args.runs):
        ap.error('give --dol or --runs')
    runs = parse_runs(args.runs) if args.runs else [
        (args.name or os.path.splitext(os.path.basename(args.dol))[0],
         os.path.abspath(args.dol), args.arg)
    ]
    os.makedirs(args.out, exist_ok=True)

    def log(text):
        print(time.strftime('%H:%M:%S ') + text, flush=True)

    if args.send_only:
        return send_only(ap, args, runs, log)

    worst = 0
    for index, (name, dol, options) in enumerate(runs):
        if not os.path.exists(dol) and not args.no_load:
            log(f'{name}: {dol} does not exist')
            worst = 1
            continue
        res = run_one(args, name, dol, options, log)
        why = f" ({res['reason']})" if res['reason'] else ''
        log(f"{name}: {res['status']} in {int(res['seconds'])} s, "
            f"{res['lines']} lines, {len(res['files'])} files{why}")
        if res['status'] != 'ok':
            worst = 1
        if index + 1 < len(runs) and not args.no_wait_back and not args.no_load:
            ports = ((args.loader_port, args.hbc_port) if args.loader else
                     (args.hbc_port,))
            if wait_either(args.wii, ports, args.back_timeout) is None:
                what = ('the loader or the Homebrew Channel'
                        if args.loader else 'the Homebrew Channel')
                log(f'the Wii did not come back ({what}) in '
                    f'{int(args.back_timeout)} s: stopping (press Reset)')
                return 2
    return worst


if __name__ == '__main__':
    sys.exit(main())
