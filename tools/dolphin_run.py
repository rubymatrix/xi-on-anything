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
logs) is printed at the end and kept in the run folder.

Exit status: 0 when --until was seen and no --fail line was; 1 when a --fail
line was; 2 when --until never came; 3 when Dolphin could not run.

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


def core(play):
    if not play:
        return CORE
    out = []
    for ln in CORE:
        key = ln.split(' = ', maxsplit=1)[0]
        out.append(f'{key} = {PLAY[key]}' if key in PLAY else ln)
    return out


def dolphin_ini(work, sd, play=False):
    lines = [
        '[Interface]', 'ConfirmStop = False', 'UsePanicHandlers = False',
        '[Analytics]', 'PermissionAsked = True', 'Enabled = False',
        '[AutoUpdate]', 'UpdateTrack = ', '[Display]', 'RenderToMain = False',
        '[Input]', 'BackgroundInput = True',
        '[Core]'
    ] + core(play) + [
        'WiiSDCardEnableFolderSync = ' + ('True' if sd else 'False'),
        '[General]', 'WiiSDCardPath = ' + str(work / 'sd.raw')
    ]
    if sd:
        lines.append(f'WiiSDCardSyncFolder = {sd}/')
    return '\n'.join(lines) + '\n'


def wait(proc, log, until, timeout):
    """Polls the log until `until` shows, Dolphin exits or time runs out."""
    start = time.time()
    while time.time() - start < timeout and proc.poll() is None:
        time.sleep(1)
        if until and log.exists() and until in log.read_text(errors='replace'):
            time.sleep(2)  # the program's last lines
            return True
    return False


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
    ap.add_argument('--until', help='stop once this text is logged')
    ap.add_argument('--fail', help='a regex: a matching line fails the run')
    ap.add_argument('--timeout', type=int, default=600, help='seconds')
    ap.add_argument('--work', type=Path, help='the run folder (default: temp)')
    ap.add_argument('--pad', choices=('ds4', 'none'), default='ds4',
                    help='the controller on Wii Remote 1 (default: a DS4)')
    ap.add_argument('--play', action='store_true',
                    help='faster, less exact emulation, for playing')
    ap.add_argument('--keep-card', action='store_true',
                    help='keep the SD card image and files after the run')
    a = ap.parse_args()

    exe = dolphin()
    if not exe:
        print('dolphin_run.py: no Dolphin; set XI_DOLPHIN', file=sys.stderr)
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
    (user / 'Config/Dolphin.ini').write_text(dolphin_ini(work, sd, a.play))
    (user / 'Config/GFX.ini').write_text(GFX_PLAY if a.play else GFX)
    (user / 'Config/Logger.ini').write_text(LOGGER)
    if a.pad == 'ds4':
        (user / 'Config/WiimoteNew.ini').write_text(DS4)
    program = work / a.program.name
    shutil.copyfile(a.program, program)

    log = user / 'Logs/dolphin.log'
    with subprocess.Popen([exe, '-u', str(user), '-b', '-e',
                           str(program)],
                          stdout=subprocess.DEVNULL,
                          stderr=subprocess.DEVNULL) as proc:
        seen = wait(proc, log, a.until, a.timeout)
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
    if not a.keep_card:
        # The card is the size of everything on it: keep the logs only.
        logs = work / 'logs'
        logs.mkdir(exist_ok=True)
        if sd:
            for f in (sd / APP_DIR).glob('*.log'):
                shutil.move(str(f), logs / f.name)
            shutil.rmtree(sd, ignore_errors=True)
        (work / 'sd.raw').unlink(missing_ok=True)
    failed = a.fail and any(re.search(a.fail, ln) for ln in lines)
    seen = seen or bool(a.until and any(a.until in ln for ln in lines))
    print(f'--- run folder {work}; until seen: {seen}; failed: {failed}')
    if failed:
        return 1
    return 0 if seen or not a.until else 2


if __name__ == '__main__':
    sys.exit(main())
