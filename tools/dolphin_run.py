#!/usr/bin/env python3
"""Run a Wii program in Dolphin, set up as close to a console as it gets.

  python3 tools/dolphin_run.py build/wii/plat_test.dol --sd build/wii/sd \\
      --until "plat-test: done" --fail "^FAIL "

Dolphin gets a user folder of its own, so a person's own settings never
change a run. The settings:

- one CPU thread, in lockstep with the GPU, so the CPU and GPU take turns as
  on the console;
- the console's clock, not overclocked, at full speed and no faster;
- the MMU, the data cache and floating-point results emulated exactly;
- EFB and XFB copies written to emulated memory, as the console does.

--play trades exactness for speed (two threads, no cache emulation), to
play rather than measure.

Dolphin still counts the CPU's time by instruction estimates and does not
time the GPU at all, so frame times here only point at problems. Measure
speed on a console.

--sd is a folder synced in as the SD card. What the program writes there (its
logs) is printed at the end and kept in the run folder. --sd-out copies out
every file the run added or changed on the card.

--screenshot saves the last frame Dolphin drew, from its frame dump: no
window has to be in front. --stamp times a run by its own log lines, for an
--unthrottled bench whose boot time would swamp the wall clock. --backtrace
runs under gdb through Dolphin's GDB stub and prints where every thread is
at the end.

Exit status: 0 when --until was seen and no --fail line was; 1 when a --fail
line was, or the run went --idle; 2 when --until never came; 3 when Dolphin
could not run.

XI_DOLPHIN is Dolphin's executable; else the macOS app or dolphin-emu.
"""
import argparse
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

APP_DIR = 'apps/xi-on-anything'

CORE = [
    'CPUThread = False',
    'SyncGPU = True',
    'OverclockEnable = False',
    'Overclock = 1.0',
    'EmulationSpeed = 1.0',
    'MMU = True',
    'AccurateCPUCache = True',
    'FPRF = True',
    'AccurateNaNs = True',
    'FastDiscSpeed = False',
    'RAMOverrideEnable = False',
    'VISkip = False',
    'WiiSDCard = True',
    'WiiSDCardAllowWrites = True',
    # No GameCube controllers, as on a Wii with none plugged in: Dolphin's
    # default one reads the keyboard, and Start on it ends a run.
    'SIDevice0 = 0',
    'SIDevice1 = 0',
    'SIDevice2 = 0',
    'SIDevice3 = 0',
]

GFX = """[Settings]
FastDepthCalc = False
[Hacks]
EFBAccessEnable = True
BBoxEnable = True
EFBToTextureEnable = False
XFBToTextureEnable = False
ImmediateXFBEnable = False
DeferEFBCopies = False
SkipDuplicateXFBs = False
EFBEmulateFormatChanges = True
"""

# A DualShock 4 on Wii Remote 1's Classic Controller, the game's gamepad.
# Buttons by position, as on the Classic Controller: Circle is A, Cross is B.
# The Mac's mouse is the Wii Remote's pointer, its click the Remote's A.
DS4 = """[Wiimote1]
Device = SDL/0/PS4 Controller
Source = 1
Extension = Classic
Buttons/A = `Quartz/0/Keyboard & Mouse:Click 0`
Buttons/Home = Guide
IR/Up = `Quartz/0/Keyboard & Mouse:Cursor Y-`
IR/Down = `Quartz/0/Keyboard & Mouse:Cursor Y+`
IR/Left = `Quartz/0/Keyboard & Mouse:Cursor X-`
IR/Right = `Quartz/0/Keyboard & Mouse:Cursor X+`
Classic/Buttons/A = `Button E`
Classic/Buttons/B = `Button S`
Classic/Buttons/X = `Button N`
Classic/Buttons/Y = `Button W`
Classic/Buttons/ZL = `Shoulder L`
Classic/Buttons/ZR = `Shoulder R`
Classic/Buttons/- = Back
Classic/Buttons/+ = Start
Classic/Buttons/Home = Guide
Classic/Left Stick/Up = `Left Y-`
Classic/Left Stick/Down = `Left Y+`
Classic/Left Stick/Left = `Left X-`
Classic/Left Stick/Right = `Left X+`
Classic/Right Stick/Up = `Right Y-`
Classic/Right Stick/Down = `Right Y+`
Classic/Right Stick/Left = `Right X-`
Classic/Right Stick/Right = `Right X+`
Classic/Triggers/L = `Trigger L`
Classic/Triggers/R = `Trigger R`
Classic/Triggers/L-Analog = `Trigger L`
Classic/Triggers/R-Analog = `Trigger R`
Classic/D-Pad/Up = `Pad N`
Classic/D-Pad/Down = `Pad S`
Classic/D-Pad/Left = `Pad W`
Classic/D-Pad/Right = `Pad E`
[Wiimote2]
Source = 0
[Wiimote3]
Source = 0
[Wiimote4]
Source = 0
"""

# --play's GPU shortcuts: EFB and XFB copies kept on the host GPU, copies
# deferred, no CPU reads of the EFB. Much faster; a program that reads a
# copy back with the CPU sees stale data.
GFX_PLAY = """[Settings]
FastDepthCalc = True
[Hacks]
EFBAccessEnable = False
BBoxEnable = False
EFBToTextureEnable = True
XFBToTextureEnable = True
ImmediateXFBEnable = False
DeferEFBCopies = True
SkipDuplicateXFBs = True
EFBEmulateFormatChanges = False
"""

LOGGER = """[Logs]
OSREPORT = True
OSREPORT_HLE = True
BOOT = True
POWERPC = True
MASTER = True
[Options]
Verbosity = 4
WriteToFile = True
WriteToConsole = False
WriteToWindow = False
"""


def dolphin():
    env = os.environ.get('XI_DOLPHIN')
    if env:
        return env
    mac = '/Applications/Dolphin.app/Contents/MacOS/Dolphin'
    if os.path.exists(mac):
        return mac
    for name in ('dolphin-emu-nogui', 'dolphin-emu'):
        if shutil.which(name):
            return shutil.which(name)
    return None


def clone(src, dst):
    """Copies a file as an APFS clone on macOS (no new disk space)."""
    if sys.platform == 'darwin' and subprocess.run(
            ['cp', '-c', src, dst], check=False).returncode == 0:
        return dst
    return shutil.copy2(src, dst)


# --play: fast enough on a Mac to play, at the cost of exactness. The game
# still sees the console's clock, so its own frame times stay comparable.
PLAY = {
    'CPUThread': 'True',
    'SyncGPU': 'False',
    'AccurateCPUCache': 'False',
}


def core(play, unthrottled=False):
    over = dict(PLAY) if play else {}
    if unthrottled:
        # The program still sees the console's clock; emulated time only
        # passes sooner where the host has speed to spare.
        over['EmulationSpeed'] = '0.0'
    out = []
    for ln in CORE:
        key = ln.split(' = ', maxsplit=1)[0]
        out.append(f'{key} = {over[key]}' if key in over else ln)
    return out


def dolphin_ini(work, sd, play=False, unthrottled=False, gdb_port=0,
                dump_frames=False, dump_audio=False):
    lines = [
        '[Interface]', 'ConfirmStop = False', 'UsePanicHandlers = False',
        '[Analytics]', 'PermissionAsked = True', 'Enabled = False',
        '[AutoUpdate]', 'UpdateTrack = ', '[Display]', 'RenderToMain = False',
        '[Input]', 'BackgroundInput = True',
        '[Core]'
    ] + core(play, unthrottled) + [
        'WiiSDCardEnableFolderSync = ' + ('True' if sd else 'False'),
        '[General]', 'WiiSDCardPath = ' + str(work / 'sd.raw')
    ]
    if sd:
        lines.append(f'WiiSDCardSyncFolder = {sd}/')
    if gdb_port:
        # Dolphin waits for the debugger before it runs the program.
        lines.append(f'GDBPort = {gdb_port}')
    if dump_frames:
        lines += ['[Movie]', 'DumpFrames = True', 'DumpFramesSilent = True']
    if dump_audio:
        lines += ['[DSP]', 'DumpAudio = True', 'DumpAudioSilent = True']
    return '\n'.join(lines) + '\n'


def gfx_ini(play, dump_frames):
    text = GFX_PLAY if play else GFX
    if dump_frames:
        # PNGs rather than a video: --screenshot takes the newest.
        text = text.replace('[Settings]\n',
                            '[Settings]\nDumpFramesAsImages = True\n', 1)
    return text


# Dolphin's own stamp on a log line: the host's clock as minutes, seconds
# and milliseconds of the hour.
LOG_CLOCK = re.compile(r'^(\d+):(\d\d):(\d\d\d) ')


class LineStamps:
    """--stamp: when each log line matching a pattern first appeared.

    Each stamp has the wall-clock second from Dolphin's start (polled, so up
    to a quarter second late) and Dolphin's own stamp on the line (to the
    millisecond, no poll in it): the number to compare.
    """

    def __init__(self, pattern, started):
        self.pattern, self.started = pattern, started
        self.seen = 0
        # (seconds, log clock in seconds of the hour, line, after the end)
        self.stamps = []

    def update(self, lines, now, late=False):
        for raw in lines[self.seen:]:
            line = raw.split(']: ', 1)[-1]
            if self.pattern.search(line):
                c = LOG_CLOCK.match(raw)
                at = (int(c[1]) * 60 + int(c[2]) + int(c[3]) / 1000
                      if c else None)
                self.stamps.append((now - self.started, at, line, late))
        self.seen = max(self.seen, len(lines))

    def report(self):
        out, before = [], None
        for seconds, at, line, late in self.stamps:
            since = ''
            if before is not None:
                since = f' (+{seconds - before[0]:.2f}'
                if at is not None and before[1] is not None:
                    since += f'; log clock +{(at - before[1]) % 3600:.3f}'
                since += ')'
            mark = " (after the run's end: at most)" if late else ''
            out.append(f'stamp {seconds:8.2f} s{since}{mark}: {line}')
            before = (seconds, at)
        if len(self.stamps) >= 2:
            first, last = self.stamps[0], self.stamps[-1]
            span = (f'stamps: {len(self.stamps)} lines, '
                    f'{last[0] - first[0]:.2f} s from the first to the last')
            if first[1] is not None and last[1] is not None:
                clock = (last[1] - first[1]) % 3600
                span += f" (Dolphin's log clock: {clock:.3f} s)"
            out.append(span)
        elif not self.stamps:
            out.append('stamps: no line matched --stamp')
        return out


def complete_lines(log, whole=False):
    """The log's OSREPORT lines as written, stamp first.

    A last line still being written is left out unless whole.
    """
    if not log.exists():
        return []
    text = log.read_text(errors='replace')
    if not whole and not text.endswith('\n'):
        text = text[:text.rfind('\n') + 1]
    return [ln for ln in text.splitlines() if 'OSREPORT' in ln]


def watch(proc, log, a, stamps):
    """Polls the log until --until, a --fail end, --idle or the time limit.

    A --fail line ends the run --fail-grace seconds later, so what the
    program writes after it still reaches the log. Returns (until seen,
    failed).
    """
    fail = re.compile(a.fail) if a.fail else None
    start = time.monotonic()
    deadline = start + a.timeout
    failed = False
    count, changed = 0, start
    step = 0.25 if stamps or a.screenshot else 1
    while time.monotonic() < deadline and proc.poll() is None:
        time.sleep(step)
        now = time.monotonic()
        if stamps:
            stamps.update(complete_lines(log), now)
        lines = program_lines(log) if log.exists() else []
        if len(lines) != count:
            count, changed = len(lines), now
        if not failed and fail and any(fail.search(ln) for ln in lines):
            failed = True
            deadline = min(deadline, now + a.fail_grace)
            print(f'dolphin_run.py: a --fail line after {now - start:.0f} '
                  f's; ending the run in {a.fail_grace:g} s',
                  file=sys.stderr)
        if a.idle and now - changed > a.idle:
            print(f'dolphin_run.py: no new line for {a.idle:g} s; ending '
                  'the run', file=sys.stderr)
            return False, True
        if (a.until and not failed and log.exists() and
                a.until in log.read_text(errors='replace')):
            time.sleep(2)  # the program's last lines, the frame after
            return True, failed
    return False, failed


def newest_frame(user):
    frames = list((user / 'Dump/Frames').glob('*.png'))
    return max(frames, key=lambda f: f.stat().st_mtime_ns) if frames else None


def find_gdb():
    """A gdb that knows PowerPC: XI_GDB, powerpc-eabi-gdb, gdb-multiarch."""
    if os.environ.get('XI_GDB'):
        return os.environ['XI_GDB']
    for name in ('powerpc-eabi-gdb', 'gdb-multiarch'):
        if shutil.which(name):
            return shutil.which(name)
    gdb = shutil.which('gdb')
    if gdb:
        conf = subprocess.run([gdb, '--configuration'], capture_output=True,
                              text=True, check=False).stdout
        if '--enable-targets=all' in conf:
            return gdb
    return None


GDB_PORT = 55020


def start_gdb(gdb, elf, breakpoints):
    """gdb on Dolphin's stub, the program let go; its stdin takes more."""
    cmds = [
        'set pagination off', 'set confirm off',
        'set architecture powerpc:750', f'file {elf}',
        # The stub answers the trace status query with a bare OK, which gdb
        # takes for an error.
        'set remote trace-status-packet off', 'set remotetimeout 60',
        f'target remote 127.0.0.1:{GDB_PORT}'
    ] + [f'break {b}' for b in breakpoints] + ['continue']
    args = [gdb, '-q', '-nx']
    for c in cmds:
        args += ['-ex', c]
    # pylint: disable-next=consider-using-with
    return subprocess.Popen(args, stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True)


# The stub shows only the CPU, often in the idle thread while the program's
# threads wait. libogc links its threads from s_firstThread, each with the
# context it was switched out with: each is loaded into the registers in
# turn for gdb to unwind.
THREADS_GDB = """
set $wl_thread = s_firstThread
set $wl_count = 0
while $wl_thread != 0 && $wl_count < 32
  printf "\\n--- thread %p, state %d, priority %d\\n", $wl_thread, \
$wl_thread->state, $wl_thread->prio
  if $wl_thread->ctx.gpr[1] != 0
    set $pc = $wl_thread->ctx.pc
    set $lr = $wl_thread->ctx.lr
    set $r1 = $wl_thread->ctx.gpr[1]
    bt 24
  end
  set $wl_thread = $wl_thread->next
  set $wl_count = $wl_count + 1
end
"""


def gdb_backtrace(proc):
    """Stops the program; the CPU's backtrace, then every libogc thread's."""
    proc.send_signal(signal.SIGINT)
    time.sleep(1)
    cmds = ('printf "--- the CPU\\n"\nbt 24\ninfo registers pc lr r1\n' +
            THREADS_GDB + 'kill\nquit\n')
    try:
        out, _ = proc.communicate(cmds, timeout=120)
    except subprocess.TimeoutExpired:
        proc.kill()
        out, _ = proc.communicate()
    return out


SMALL_FILE = 1 << 20


def card_changes(source, card):
    """The card's files that source lacks or that differ from it.

    A different size, or different bytes for a file of 1 MiB or less: a
    game's data is not read twice. Dolphin may write every file back with a
    new time, so times say nothing.
    """
    changed = []
    for path in sorted(card.rglob('*')):
        if path.is_dir():
            continue
        rel = path.relative_to(card)
        orig = source / rel
        if not orig.is_file():
            changed.append(rel)
            continue
        size = path.stat().st_size
        if size != orig.stat().st_size or (
                size <= SMALL_FILE and path.read_bytes() != orig.read_bytes()):
            changed.append(rel)
    return changed


def copy_out(source, card, dest):
    """What the run changed on the card, copied to dest; the paths."""
    changed = card_changes(source, card)
    for rel in changed:
        (dest / rel).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(card / rel, dest / rel)
    return changed


def copy_dump(src, pattern_, dest, what):
    files = sorted(src.glob(pattern_))
    dest.mkdir(parents=True, exist_ok=True)
    for f in files:
        shutil.copyfile(f, dest / f.name)
    print(f'{what}: {len(files)} in {dest}')


def program_lines(log):
    """The program's own lines from Dolphin's log, and Dolphin's warnings."""
    out = []
    for ln in log.read_text(errors='replace').splitlines():
        m = re.search(r'\b([NWE])\[(OSREPORT[A-Z_]*|POWERPC|BOOT)\]: (.*)', ln)
        if m and not m.group(3).startswith(('ISI exception', 'DSI exception')):
            out.append(m.group(3))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n', 1)[0])
    ap.add_argument('program', type=Path)
    ap.add_argument('--sd', type=Path, help='a folder to sync in as sd:/')
    ap.add_argument('--sd-out', type=Path, metavar='DIR',
                    help='after the run, copy here the files the program '
                    'added or changed on the card')
    ap.add_argument('--until', help='stop once this text is logged')
    ap.add_argument('--fail', help='a regex: a matching line fails the run')
    ap.add_argument('--fail-grace', type=float, default=15,
                    help='seconds a run goes on after a --fail line '
                    '(default 15)')
    ap.add_argument('--idle', type=float, default=0,
                    help='fail the run when no new line comes for this '
                    'many seconds (default never)')
    ap.add_argument('--timeout', '--seconds', type=float, default=600,
                    help='seconds')
    ap.add_argument('--work', type=Path, help='the run folder (default: temp)')
    ap.add_argument('--pad', choices=('ds4', 'none'), default='ds4',
                    help='the controller on Wii Remote 1 (default: a DS4)')
    ap.add_argument('--play', action='store_true',
                    help='faster, less exact emulation, for playing')
    ap.add_argument('--unthrottled', action='store_true',
                    help='no speed limit; the program sees no difference')
    ap.add_argument('--mmu', action='store_true',
                    help='accepted for old scripts: the MMU is always on')
    ap.add_argument('--config', action='append', default=[],
                    metavar='SYSTEM.SECTION.KEY=VALUE',
                    help="a Dolphin setting for this run (Dolphin's -C)")
    ap.add_argument('--screenshot', type=Path,
                    help='save the last frame drawn here (PNG)')
    ap.add_argument('--dump-frames', type=Path, metavar='DIR',
                    help='every frame as a PNG in this folder')
    ap.add_argument('--dump-audio', type=Path, metavar='DIR',
                    help="the console's audio output as WAV files here")
    ap.add_argument('--stamp', metavar='REGEX',
                    help='print when each line matching this first came')
    ap.add_argument('--backtrace', type=Path, metavar='ELF',
                    help='run under gdb with these symbols; at the end, '
                    "print every thread's backtrace")
    ap.add_argument('--break', dest='break_at', action='append', default=[],
                    metavar='SYMBOL',
                    help='with --backtrace: stop there instead')
    ap.add_argument('--keep-card', action='store_true',
                    help='keep the SD card image and files after the run')
    a = ap.parse_args()
    if a.sd_out and not a.sd:
        ap.error('--sd-out needs --sd')

    exe = dolphin()
    if not exe:
        print('dolphin_run.py: no Dolphin; set XI_DOLPHIN', file=sys.stderr)
        return 3
    gdb = None
    if a.backtrace:
        gdb = find_gdb()
        if not gdb:
            print('dolphin_run.py: --backtrace needs a gdb that knows '
                  'PowerPC (XI_GDB, powerpc-eabi-gdb, gdb-multiarch)',
                  file=sys.stderr)
            return 3
    work = a.work or Path(tempfile.mkdtemp(prefix='xi-dolphin-'))
    shutil.rmtree(work, ignore_errors=True)
    user = work / 'user'
    (user / 'Config').mkdir(parents=True)
    sd = None
    if a.sd:
        sd = work / 'sd'
        # One clone of the whole folder on macOS: a call a file is slow.
        if sys.platform != 'darwin' or subprocess.run(
                ['cp', '-cR', str(a.sd), str(sd)], check=False).returncode:
            shutil.copytree(a.sd, sd, copy_function=clone)
    frames = bool(a.screenshot or a.dump_frames)
    (user / 'Config/Dolphin.ini').write_text(
        dolphin_ini(work, sd, a.play, a.unthrottled,
                    GDB_PORT if gdb else 0, frames, bool(a.dump_audio)))
    (user / 'Config/GFX.ini').write_text(gfx_ini(a.play, frames))
    (user / 'Config/Logger.ini').write_text(LOGGER)
    if a.pad == 'ds4':
        (user / 'Config/WiimoteNew.ini').write_text(DS4)
    program = work / a.program.name
    shutil.copyfile(a.program, program)

    log = user / 'Logs/dolphin.log'
    config = [x for c in a.config for x in ('-C', c)]
    started = time.monotonic()
    stamps = LineStamps(re.compile(a.stamp), started) if a.stamp else None
    debugger = None
    with subprocess.Popen([exe, '-u', str(user), '-b'] + config +
                          ['-e', str(program)],
                          stdout=subprocess.DEVNULL,
                          stderr=subprocess.DEVNULL) as proc:
        if gdb:
            debugger = start_gdb(gdb, a.backtrace, a.break_at)
        seen, failed = watch(proc, log, a, stamps)
        if proc.poll() is not None and not seen:
            print('dolphin_run.py: Dolphin exited by itself after '
                  f'{time.monotonic() - started:.0f} s', file=sys.stderr)
        if debugger:
            print('backtrace:')
            for ln in gdb_backtrace(debugger).splitlines():
                if ln.strip() and not ln.startswith(
                        ('warning:', 'Type ', 'For help')):
                    print('  ' + ln)
        if a.screenshot:
            shot = newest_frame(user)
            if shot:
                a.screenshot.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(shot, a.screenshot)
                print(f'screenshot: {a.screenshot}')
            else:
                print('dolphin_run.py: no screenshot: no frame was drawn',
                      file=sys.stderr)
        if proc.poll() is None:
            # Stopping writes the SD card back to the synced folder.
            proc.send_signal(signal.SIGTERM)
            try:
                proc.wait(30)
            except subprocess.TimeoutExpired:
                proc.kill()

    lines = program_lines(log) if log.exists() else []
    if sd:
        for f in sorted((sd / APP_DIR).glob('*.log')):
            lines += f.read_text(errors='replace').splitlines()
            print(f'== {f}')
    print('\n'.join(lines))
    if stamps:
        stamps.update(complete_lines(log, whole=True), time.monotonic(),
                      late=True)
        for ln in stamps.report():
            print('dolphin_run.py: ' + ln)
    if a.sd_out:
        copied = copy_out(a.sd, sd, a.sd_out)
        print(f'sd out: {len(copied)} files in {a.sd_out}' +
              ''.join(f'\n  {rel}' for rel in copied[:20]))
    if a.dump_frames:
        copy_dump(user / 'Dump/Frames', '*.png', a.dump_frames, 'frames')
    if a.dump_audio:
        copy_dump(user / 'Dump/Audio', '*.wav', a.dump_audio, 'audio')
    if not a.keep_card:
        # The card is the size of everything on it: keep the logs only.
        logs = work / 'logs'
        logs.mkdir(exist_ok=True)
        if sd:
            for f in (sd / APP_DIR).glob('*.log'):
                shutil.move(str(f), logs / f.name)
            shutil.rmtree(sd, ignore_errors=True)
        (work / 'sd.raw').unlink(missing_ok=True)
        shutil.rmtree(user / 'Dump', ignore_errors=True)
    failed = failed or bool(a.fail and
                            any(re.search(a.fail, ln) for ln in lines))
    seen = seen or bool(a.until and any(a.until in ln for ln in lines))
    print(f'--- run folder {work}; until seen: {seen}; failed: {failed}; '
          f'{time.monotonic() - started:.1f} s')
    if failed:
        return 1
    return 0 if seen or not a.until else 2


if __name__ == '__main__':
    sys.exit(main())
