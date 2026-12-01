#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""One check of a console boot, for every batch script.

Before the last run's listener is killed (it writes result.json at its end;
stopping it earlier loses it):
  wii_boot_check.py --dir <netruns folder> --prev-run <last name> \\
      --prev-wait 75

After a run is started, some seconds in (exit status 0: nothing wrong,
1: a problem, 2: a usage error):
  wii_boot_check.py --dir <netruns folder> --run <name> --after 90 \\
      --since <epoch of the start> [--send-rc <the sender's exit code>] \\
      [--send-log <its output>] [--limit <the game's seconds>] \\
      [--loader <wii ip>:7779] [--zone-ins N] [--json]

Each check prints a line `ok`, `FAIL` or `skip`:
  started   the run's folder exists and the game connected (log.txt). A
            listener that could not listen says so in its result.json.
  send      the sender's exit code (--send-rc) and its output (--send-log:
            "not delivered", "failed", "no loader"...); skip when neither
            is given.
  previous  the previous run's result.json is written and not provisional
            (status running). A provisional one not refreshed for 45 s fails
            at once: its listener is gone.
  exit      the game's `done: exit N` line says 0 (3 is a fatal error's way
            out); skip before it.
  zone-in   at least --zone-ins `[heap] zone-in:` lines (FFXI_HEAP_LOG on).
  route     fails when the latest --loading-samples [gx] fps lines after the
            first zone-in all show the loading screen's draw count
            (--loading-draws; a scene shows hundreds) and the game's error
            0x7d3 came more than once: the scene never loads. A working run
            has it once.
  loader    the loader answers before limit - 20 s with no exit line: the
            game came back early (a crash). Needs --loader, --limit and
            --since.
  beats     the log still grows (--silent seconds) unless the run ended, and
            no 12 beats in a row have +0 frames.
  ios       no IOS call of 2 s or more in a beat.
  shots     no `not read back` shot failure.
  cleaner   with --require-cleaner, the game cleaned pages and never said
            its cleaner was off or dead.

Other modes:
  --wait-loader <host>:<port> [--timeout 120]
        connects until it answers (the resident loader takes a silent
        connection); 0 when it answered, 1 when not in time.
  --lock [--lock-file F] [--owner NAME] [--lock-pid $$] [--lock-wait S]
         [--lock-ttl S]
  --unlock [--lock-file F] [--owner NAME]
        one lock file for the console, so two scripts cannot both drive it.
  --touch-lock
        refreshes a held lock's time, so a long batch outlives the ttl.

The lock is a file made exclusively. It names its owner (with --lock-pid,
the script's pid and host too). It is stale after --lock-ttl seconds, or
when that pid is gone on the same host. The owner is --owner, else host:pid,
so two scripts never share one by default; with a pid on both sides the
pids must match too. Give the same --owner and --lock-pid to --lock,
--touch-lock and --unlock. A stale lock is renamed aside and removed only
when it is still the file judged stale: another waiter may have taken a
fresh one meanwhile. Standard library only.
"""

import argparse
import json
import os
import re
import socket
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
# One reading of the game's log for the harness and this check.
import wii_net_run  # pylint: disable=wrong-import-position

STALLED_BEATS = 12
LOADING_DRAWS = 20


def read_lines(path):
    try:
        with open(path, encoding='utf-8', errors='replace') as f:
            return f.read().splitlines()
    except OSError:
        return None


def check_send(rc, send_log):
    """(status, text); 'skip' when neither the code nor the output is given."""
    if rc is None and not send_log:
        return 'skip', 'not given (--send-rc / --send-log)'
    if rc is not None and rc != 0:
        return 'FAIL', f'the sender exited {rc}'
    if send_log:
        text = read_lines(send_log) or []
        for ln in text:
            low = ln.lower()
            if ('not delivered' in low or 'failed' in low or 'did not' in low or
                    'nothing answers' in low):
                return 'FAIL', 'the sender said: ' + ln.strip()[:160]
        if text and not any('delivered' in ln.lower() or
                            'program to the resident loader' in ln
                            for ln in text):
            return 'FAIL', "the sender's output has no 'delivered' line"
    return 'ok', 'delivered'


def check_previous(out_dir, prev, wait):
    """(ok, text): the previous run's result.json, waited for up to `wait`."""
    path = os.path.join(out_dir, prev, 'result.json')
    end = time.time() + wait
    while True:
        status = None
        try:
            with open(path, encoding='utf-8') as f:
                status = json.load(f).get('status')
        except (OSError, ValueError):
            pass
        if status is not None and status != 'running':
            return True, f'{prev}: result.json {status}'
        if status == 'running':
            try:
                age = time.time() - os.path.getmtime(path)
            except OSError:
                age = 0
            if age > wii_net_run.STALE_SECONDS:
                # A live listener refreshes it every 15 s, even while it
                # waits for a reconnect.
                return False, (
                    f'{prev}: result.json still running and not refreshed '
                    f'for {int(age)} s: its listener is gone '
                    '(wii_net_run.py --rebuild-result '
                    f'{os.path.join(out_dir, prev)})')
        if time.time() >= end:
            what = 'missing' if status is None else 'still running'
            return False, (f'{prev}: result.json {what} after {int(wait)} s: '
                           'its listener has not finished (do not stop it '
                           'yet)')
        time.sleep(1)


def tcp_answers(host, port, timeout=2):
    try:
        socket.create_connection((host, port), timeout=timeout).close()
        return True
    except OSError:
        return False


def wait_loader(host, port, seconds):
    end = time.time() + seconds
    while True:
        if tcp_answers(host, port):
            return True
        if time.time() >= end:
            return False
        time.sleep(1)


def split_hostport(text):
    host, _, port = text.rpartition(':')
    if not host or not port.isdigit():
        raise SystemExit(f'{text}: expected <host>:<port>')
    return host, int(port)


def check_cleaner(lines):
    pages = 0
    for line in lines:
        if line.startswith('[mmu] the cleaner gave up:'):
            return 'FAIL', line
        if not line.startswith('[beat]'):
            continue
        match = re.search(
            r'; clean \((\d+) ahead([^)]*)\): (\d+) pages cleaned in '
            r'(\d+) batches', line)
        if match:
            if int(match[1]) == 0 or 'GAVE UP' in match[2]:
                return 'FAIL', match[0][2:]
            if int(match[4]):
                pages += int(match[3])
    if pages:
        return 'ok', f'{pages} pages cleaned'
    return 'FAIL', 'no pages cleaned in reported batches'


def check_started(run_dir, elapsed):
    """The 'started' check when there is no log: why the game never came."""
    res = None
    try:
        with open(os.path.join(run_dir, 'result.json'), encoding='utf-8') as f:
            res = json.load(f)
    except (OSError, ValueError):
        pass
    if res and res.get('status') not in (None, 'running'):
        return ('started', 'FAIL',
                f"the listener ended {res.get('status')} with no log: "
                f"{str(res.get('reason', ''))[:160]}")
    return ('started', 'FAIL', 'the listener is up but the game never '
            f'connected (no log.txt after {int(elapsed)} s)')


def check_exit(rep):
    if rep['exit_code'] is None:
        return ('exit', 'skip', 'no exit line yet')
    if rep['exit_code'] == 0:
        return ('exit', 'ok', 'done: exit 0')
    fatal = ': ' + rep['fatal'][-1][:160] if rep['fatal'] else ''
    return ('exit', 'FAIL', f"the game exited {rep['exit_code']} (3: a fatal "
            f"error's way out){fatal}")


def check_route(a, rep):
    after = rep['draws_after_zone']
    tail = after[-a.loading_samples:]
    if (rep['zone_ins'] and len(tail) >= a.loading_samples and
            max(tail) <= a.loading_draws and rep['e7d3'] > 1):
        return ('route', 'FAIL',
                f'the last {len(tail)} [gx] samples after the zone-in show '
                f"{max(tail)} draws at most (the loading screen's) and the "
                f"game's error 0x7d3 came {rep['e7d3']} times: the scene "
                'never loads')
    if not rep['zone_ins']:
        return ('route', 'skip', 'no zone-in yet')
    most = max(after) if after else 0
    return ('route', 'ok', f'draws up to {most} after the zone-in, 0x7d3 '
            f"{rep['e7d3']} time(s)")


def check_beats(rep, log_path, now, silent):
    problems = []
    if rep['exit_code'] is None:
        try:
            age = now - os.path.getmtime(log_path)
        except OSError:
            age = 0
        if age > silent:
            problems.append(f'log.txt has not grown for {int(age)} s')
    f = wii_net_run.report_fields(rep)['stall']
    run = 0
    for _, _, plus in rep['beats']:
        run = run + 1 if plus == 0 else 0
    if run >= STALLED_BEATS or f['longest_silent_run'] >= STALLED_BEATS:
        problems.append(f"{f['longest_silent_run']} beats in a row with no "
                        f"new frame (from {f['longest_silent_run_from_s']}s)")
    if problems:
        return ('beats', 'FAIL', '; '.join(problems))
    return ('beats', 'ok', f"{f['beats']} beats, longest +0 run "
            f"{f['longest_silent_run']}")


def check_run(a, now=None):
    """[(name, 'ok'|'FAIL'|'skip', text)] for the run in a.dir/a.run."""
    now = now if now is not None else time.time()
    out = []
    run_dir = os.path.join(a.dir, a.run)
    log_path = getattr(a, 'log_file', None) or os.path.join(run_dir, 'log.txt')
    # Without --since the loader check is skipped.
    since = a.since if a.since is not None else now
    elapsed = now - since

    out.append(('send',) + check_send(a.send_rc, a.send_log))

    if not os.path.isdir(run_dir):
        out.append(('started', 'FAIL',
                    f'no folder {run_dir}: the listener never started'))
        return out
    lines = read_lines(log_path)
    if lines is None:
        out.append(check_started(run_dir, elapsed))
        return out
    out.append(('started', 'ok',
                f'{len(lines)} lines in {os.path.basename(log_path)}'))
    rep = wii_net_run.analyze_log(lines)
    ended = rep['exit_code'] is not None

    out.append(check_exit(rep))

    if rep['zone_ins'] >= a.zone_ins:
        out.append(('zone-in', 'ok', f"{rep['zone_ins']} zone-in(s)"))
    else:
        out.append(
            ('zone-in', 'FAIL', f"{rep['zone_ins']} `[heap] zone-in:` line(s), "
             f'{a.zone_ins} wanted (FFXI_HEAP_LOG on?)'))

    out.append(check_route(a, rep))

    if a.loader and a.limit and a.since is not None:
        host, port = split_hostport(a.loader)
        if elapsed < a.limit - 20 and not ended and tcp_answers(host, port):
            out.append(('loader', 'FAIL',
                        f'the loader answers {int(elapsed)} s in, the '
                        f"game's limit is {int(a.limit)} s: it came back "
                        'early (a crash; no [exit] lines means no clean way '
                        'out)'))
        else:
            out.append(('loader', 'ok', 'not back early'))
    else:
        out.append(('loader', 'skip', 'needs --loader, --limit and --since'))

    out.append(check_beats(rep, log_path, now, a.silent))

    if rep['long_ios']:
        worst = max(rep['long_ios'], key=lambda x: x['ms'])
        out.append(('ios', 'FAIL',
                    f"{len(rep['long_ios'])} IOS call(s) of 2 s or more, the "
                    f"longest {worst['ms']} ms ({worst['call']}, beat "
                    f"{worst['beat_s']}s)"))
    else:
        out.append(('ios', 'ok', 'no IOS call of 2 s or more'))

    if rep['not_read_back']:
        out.append(
            ('shots', 'FAIL', f"not read back: frames {rep['not_read_back']}"))
    else:
        out.append(('shots', 'ok',
                    f"{len(rep['written'])} written, none not read back"))
    if a.require_cleaner:
        out.append(('cleaner',) + check_cleaner(lines))
    return out


LOCK_DEFAULT = '.console.lock'


def lock_path(a):
    return (a.lock_file or os.environ.get('WII_CONSOLE_LOCK') or
            os.path.join(a.dir or '.', LOCK_DEFAULT))


def lock_info(path):
    try:
        with open(path, encoding='utf-8') as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def pid_alive(pid):
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except OSError:
        # Not ours to signal, so it exists; Windows' os.kill differs too.
        return True


def lock_stale(path, ttl):
    info = lock_info(path)
    try:
        age = time.time() - os.path.getmtime(path)
    except OSError:
        return True
    if age > ttl:
        return True
    if (info and info.get('host') == socket.gethostname() and
            isinstance(info.get('pid'), int) and os.name == 'posix' and
            not pid_alive(info['pid'])):
        return True
    return info is None and age > 5  # half-written and abandoned


def default_owner(pid=None):
    """host:pid, so two scripts that leave out --owner never share one.

    The pid is --lock-pid's (the script's $$), else this process's parent's:
    the script that calls this.
    """
    return f'{socket.gethostname()}:{pid if pid is not None else os.getppid()}'


def is_ours(info, owner, pid):
    """The lock names this owner and, when both say a pid, the same pid."""
    if not info or info.get('owner') != owner:
        return False
    return pid is None or info.get('pid') is None or info.get('pid') == pid


def remove_stale(path, ino):
    """Removes the stale lock file, only when it is still that file (`ino`).

    Another waiter may have removed it and taken a fresh lock since. It is
    renamed aside first (atomic), and a fresh lock renamed by mistake is put
    back. True when removed.
    """
    aside = f'{path}.stale.{os.getpid()}.{int(time.time() * 1000)}'
    try:
        os.rename(path, aside)
    except OSError:
        return False
    try:
        same = os.stat(aside).st_ino == ino
    except OSError:
        same = False
    if same:
        try:
            os.remove(aside)
        except OSError:
            pass
        return True
    try:
        # Fails when yet another lock was made meanwhile: that one stays.
        os.link(aside, path)
    except OSError:
        pass
    try:
        os.remove(aside)
    except OSError:
        pass
    return False


def acquire(path, owner, wait, ttl, pid=None):
    """True when the lock is ours now; False if another holds it all `wait`."""
    end = time.time() + wait
    while True:
        try:
            fd = os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
            with os.fdopen(fd, 'w') as f:
                json.dump(
                    {
                        'owner': owner,
                        'host': socket.gethostname(),
                        'pid': pid,
                        'since': time.time()
                    }, f)
            return True
        except FileExistsError:
            info = lock_info(path)
            if is_ours(info, owner, pid):
                return True
            try:
                ino = os.stat(path).st_ino
            except OSError:
                continue  # gone meanwhile: try to make it
            if lock_stale(path, ttl):
                remove_stale(path, ino)
                continue
            if time.time() >= end:
                return False
            time.sleep(1)


def release(path, owner, force, pid=None):
    info = lock_info(path)
    if info is None:
        return True
    if not is_ours(info, owner, pid) and not force:
        return False
    try:
        os.remove(path)
    except OSError:
        pass
    return True


def parse_args(argv):
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    add = ap.add_argument
    add('--dir', help='the folder of the run folders (wii_net_run.py --out)')
    add('--run', help="the run's name")
    add('--log-file',
        help='check an independently recovered log instead of the live '
        'log.txt')
    add('--since',
        type=float,
        help='epoch seconds the boot started (default: now)')
    add('--after',
        type=float,
        default=0.0,
        help='wait until this many seconds after --since, then check')
    add('--send-rc', type=int, help="the sender's exit code")
    add('--send-log', help="the sender's output (a file)")
    add('--prev-run',
        help="the previous run's name: its result.json must be written")
    add('--prev-wait',
        type=float,
        default=0.0,
        help="seconds to wait for it (75 covers the listener's wait)")
    add('--limit', type=float, help="the game's FFXI_WII_TIMEOUT seconds")
    add('--loader',
        help='<host>:<port> of the resident loader (for the early-return '
        'check)')
    add('--zone-ins',
        type=int,
        default=1,
        help='zone-in lines wanted (default 1)')
    add('--loading-draws',
        type=int,
        default=LOADING_DRAWS,
        help='draws a frame of the loading screen at most')
    add('--loading-samples',
        type=int,
        default=3,
        help='how many of the latest [gx] fps lines after the zone-in must '
        "show the loading screen's draws")
    add('--silent',
        type=float,
        default=20.0,
        help='seconds without log growth that count as silent')
    add('--require-cleaner',
        action='store_true',
        help='require active cleaning for a loading comparison')
    add('--json', action='store_true', help='the answer as one JSON object')
    add('--wait-loader',
        metavar='HOST:PORT',
        help='wait until the loader (or any TCP port) answers')
    add('--timeout',
        type=float,
        default=120.0,
        help="--wait-loader's bound in seconds")
    add('--lock',
        action='store_true',
        help='take the console lock (exit 1 when another holds it)')
    add('--unlock', action='store_true', help='release the console lock')
    add('--touch-lock',
        action='store_true',
        help="refresh the held lock's time")
    add('--lock-file',
        help='the lock file (default $WII_CONSOLE_LOCK or '
        '<dir>/.console.lock)')
    add('--owner',
        help='who holds the lock (the same name takes and releases it; '
        "default host:pid, the pid --lock-pid's or else the calling "
        "script's)")
    add('--lock-wait',
        type=float,
        default=0.0,
        help="seconds to wait for another's lock")
    add('--lock-pid',
        type=int,
        help="the script's own pid ($$), the same for --lock, --touch-lock "
        'and --unlock: the lock is stale when it is gone (same host, '
        'POSIX); without it only the ttl frees a lock')
    add('--lock-ttl',
        type=float,
        default=2700.0,
        help='seconds after which a lock is stale')
    add('--force',
        action='store_true',
        help="--unlock: release another owner's lock")
    return ap, ap.parse_args(argv)


def lock_mode(a):
    path = lock_path(a)
    if a.owner is None:
        a.owner = default_owner(a.lock_pid)
    if a.lock:
        if acquire(path, a.owner, a.lock_wait, a.lock_ttl, a.lock_pid):
            print(f'lock {path} taken by {a.owner}')
            return 0
        info = lock_info(path) or {}
        since = time.strftime('%H:%M:%S', time.localtime(info.get('since', 0)))
        print(f"lock {path} held by {info.get('owner', '?')} since {since}: "
              'another script is driving the console')
        return 1
    if a.unlock:
        ok = release(path, a.owner, a.force, a.lock_pid)
        what = 'released' if ok else 'held by another owner, left'
        print(f'lock {path} {what}')
        return 0 if ok else 1
    info = lock_info(path)
    if not is_ours(info, a.owner, a.lock_pid):
        print(f'lock {path} is not held by {a.owner}')
        return 1
    os.utime(path)
    return 0


def main(argv=None):
    ap, a = parse_args(argv)
    if a.wait_loader:
        host, port = split_hostport(a.wait_loader)
        ok = wait_loader(host, port, a.timeout)
        what = 'answers' if ok else f'did not answer in {int(a.timeout)} s'
        print(f'{host}:{port} {what}')
        return 0 if ok else 1
    if a.lock or a.unlock or a.touch_lock:
        return lock_mode(a)

    if not a.dir or not (a.run or a.prev_run):
        ap.error('give --dir with --run and/or --prev-run (or --wait-loader, '
                 '--lock, --unlock)')
    results = []
    if a.prev_run:
        ok, text = check_previous(a.dir, a.prev_run, a.prev_wait)
        results.append(('previous', 'ok' if ok else 'FAIL', text))
    if a.run:
        if a.since is not None and a.after:
            wait = a.since + a.after - time.time()
            if wait > 0:
                time.sleep(wait)
        elif a.after:
            time.sleep(a.after)
        results += check_run(a)
    bad = [r for r in results if r[1] == 'FAIL']
    if a.json:
        print(
            json.dumps({
                'ok':
                    not bad,
                'checks': [{
                    'check': n,
                    'status': s,
                    'text': t
                } for n, s, t in results]
            }))
    else:
        for n, s, t in results:
            print(f'{n:<8} {s:<4} {t}')
        print('boot check: ' + (f'{len(bad)} problem(s)' if bad else 'ok'))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
