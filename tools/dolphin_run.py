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


def dolphin_ini(work, sd):
    lines = [
        '[Interface]', 'ConfirmStop = False', 'UsePanicHandlers = False',
        '[Analytics]', 'PermissionAsked = True', 'Enabled = False',
        '[AutoUpdate]', 'UpdateTrack = ', '[Display]', 'RenderToMain = False',
        '[Core]'
    ] + CORE + [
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
        shutil.copytree(a.sd, sd)
    (user / 'Config/Dolphin.ini').write_text(dolphin_ini(work, sd))
    (user / 'Config/GFX.ini').write_text(GFX)
    (user / 'Config/Logger.ini').write_text(LOGGER)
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
    failed = a.fail and any(re.search(a.fail, ln) for ln in lines)
    seen = seen or bool(a.until and any(a.until in ln for ln in lines))
    print(f'--- run folder {work}; until seen: {seen}; failed: {failed}')
    if failed:
        return 1
    return 0 if seen or not a.until else 2


if __name__ == '__main__':
    sys.exit(main())
