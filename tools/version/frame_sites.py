"""Finds the sites host/frame.c needs to run FFXiMain past 60 fps.

Records them for this build in recomp/meta/builds.json.

  python3 tools/version/frame_sites.py [--dry-run] [--list]

FFXiMain steps its world by a frame delta in sixtieths of a second. Once a
frame, the pacer measures the frame and averages the last four. It truncates
the average to whole sixtieths, clamps it between the frame-rate divisor and
20, and stores it at +0x28 of the game object. Two getters return it, never
below 1. So past 60 fps every frame counts as a whole sixtieth and the game
runs fast. host/frame.c gives the delta's users the real value instead. It
needs:

  frame_pace          (hooks) the pacer, just after it stores the delta, before it takes 60 over it
  frame_dt, frame_dt2 (wraps) the two getters (fld [obj+0x28], at least 1.0)
  frame_count         (wraps) the frame counter's getter ([obj+0x34], one more each frame): a few
                      callers turn it into time (an angle 16 degrees a frame, every 4th frame), so
                      past 60 fps it counts sixtieths instead
  frame_yield         (wraps) the lobby coroutine's wait for the next frame: the lobby counts frames
                      (a fade, the network bar kept up for so many frames) made for 30 fps, so past
                      30 fps one wait lasts a whole thirtieth - but only in the loops that count them
  frame_wait_sites    the lobby yield's return addresses inside a counted loop (dec; jne back, or
                      inc; cmp n; jl back). Its other callers poll the network's state for a value
                      that may last one frame, and keep waiting a frame at a time.
  frame_ease          (hooks) the scene camera's (title, character select, cutscenes) ease toward its
                      next pose, a fraction of the way each frame (a byte of the scene / 255): the
                      host makes the fraction one for the frame's length, so the camera keeps the
                      pace it has at 30 fps in the menus, 60 in the world
  frame_cam1..4       (hooks) the third-person camera's distance ease, a fraction of the way each frame:
                      past 100 back by half the excess, past 6 by 0.012 of it, under 3 out by 0.125
                      of the shortfall (two places). The host scales each step to the frame's length
                      (the character select's opening move is the under-3 one)
  frame_net           (wraps) the zone connection's tick (once a frame: what arrived handled, what is due
                      sent): the host runs it 30 times a second past 30 fps, as the game shipped
  frame_net_clock     the global holding its clock (+8 the milliseconds since the last frame, set once a
                      frame): the host adds the skipped frames' to the next tick's
  frame_net_wait      (wraps) the connection's wait for the server (signing in, a zone change): a step a
                      call, one call a frame, timed out at 3600 steps (FFXI-3001) - a minute at 60 fps,
                      a second on a loading screen past 3000. At divisor 0 the host steps it once a
                      sixtieth of the wall clock. Optional: not found, the rest is still written (and one
                      already there, matched some other way, kept)
  frame_cam_once      the third-person camera's two calls that count its steps this frame (n = (int)dt,
                      then "step < n" after each): past 60 fps the host has it step once every frame,
                      not once a whole sixtieth, so it moves as often as the character it follows
  frame_cam_tick, frame_cam_swing (hooks) and that step's own clocks, so a step is as long as the frame:
                      a counter down by 1 a step (made the frame's delta), and a swing behind the
                      player by a fixed amount a step (multiplied by it)
  frame_cam_wait      (hooks) and the step's wait after the player moves (4 steps before it follows again,
                      dec a step): counted in whole sixtieths, not steps,
                      since a step is a frame
  frame_look_once     the third-person camera's two eases toward the player (n = (int)dt steps of a
                      quarter / an eighth of the way): past 60 fps one step every frame
  frame_look1, frame_look2 (hooks) and their fractions (pushed for the scale), made one for the frame's length
  frame_gate1..7      (hooks) movement gates: a step this frame compared
                      with a fixed amount (0.01, 0.02, 0.0001) to tell
                      moving from standing, made for steps of a sixtieth or
                      more. Above 60 fps the host scales the step to a
                      sixtieth's worth first, so a slow walk still counts
                      as moving. Optional, as a group
  frame_gate_back     (hook) after frame_gate7's fcom, which keeps the step:
                      puts it back
  frame_kmul1..3, frame_karg1..5, frame_kst, frame_klerp, frame_vcount1..2,
  frame_vstep1..2     (hooks) and frame_once_sites: loops that step once per
                      sixtieth (an actor's drawn position and heading, the
                      first-person and lock-on cameras, a model's direction,
                      two velocity moves). The host runs each once a frame,
                      its step made one for the frame's length. Optional, as
                      a group
  frame_remote1..2    (hooks) other actors' moves toward the server's
                      position, (target - position) / R a sixtieth: after
                      fild R, the host takes off the part of a sixtieth
                      already spent, so the move ends on the target. Optional
  frame_blend1..3     (hooks) blends toward a target by min(dt * k, 1) a frame
                      (the sun's light, shadow directions): made
                      1 - (1 - k)^dt, as at 60 fps. Optional
  frame_ema_keep, frame_ema_take
                      (hooks) the walk animation's rate, old * a + new *
                      (1 - a) a frame: a made a^dt. Optional
  frame_quit1..2      (hooks) the shutdown's waits, 900 frames a stage (30 s
                      at 30 fps): counted in 30ths of a second. Optional
  frame_tick_*        (hooks) counters stepped once a drawn frame: a mount's
                      load wait, a trust's emote, the chat caret, four menu
                      cursors, the network icon. The host makes each step
                      the frame's whole sixtieths, the game's 60 fps pace.
                      Optional, as a group
  frame_poll1..2      (hooks) the help desk's polls, (int)(dt / 2) a frame
                      (none past 30 fps): made one for each 30th of a second
                      the frame crosses. Optional
  frame_turn_sub1..2, frame_turn_add1..2, frame_wind
                      (hooks) a fixed step a drawn frame (the character
                      preview's turn, cloth wind's gust), made k times the
                      frame's delta. Optional
  frame_view1..3      (hooks) right after the camera's update (third
                      person twice, first person once), and its callees
  frame_view_get, frame_view_set, frame_view_keep, frame_view_dev
                      (addresses): the game builds the view matrix once,
                      after the frame is shown, so a frame is drawn with the
                      camera of the frame before. The host builds it again
                      once the camera has moved. Optional, as a group
  frame_int_sites     the getters' return addresses whose caller truncates the delta (or a value
                      made from it: t = (int)(t - dt), n = (int)dt, i += (int)(dt * k)) into
                      integer state. A fraction there would round every frame's step to the same
                      whole number (a countdown by 1 every frame, a count that never moves), so
                      host/frame.c gives these whole sixtieths, carrying the rest to the next frame.
                      Every other caller keeps the delta as a float (positions, angles, animation
                      time) and gets it as it is.

Callers are classified by following the x87 stack after the call until the
delta (or a value made from it) is stored as a float, compared, or truncated
by the CRT's _ftol. A delta stored whole into a local (fstp [esp+x]) is
followed to where the function loads it back. It is an int site when every
load is truncated. XiControlActor::CheckContactActor does this (its 30-frame
hold before the player walks through a mob: counter -= (int)dt). So does
XiControlActor::OnMove (an actor's 1800-frame "moved lately" countdown).
Given a fraction, neither counts down past 60 fps (issue #98).
"""
import argparse
import json
import math
import os
import re
import struct
import sys

import capstone
import pefile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.dirname(HERE))  # tools/: buildinfo
import buildinfo  # noqa: E402

IMAGE = os.path.join(buildinfo.ROOT, 'generated', 'FFXiMain.unpacked.dll')

# the getter: mov ecx,[game]; fld [ecx+0x28]; fcomp [1.0]; fnstsw ax; test ah,5; jp +7;
#             fld [1.0]; ret; fld [ecx+0x28]; ret
GETTER = re.compile(re.escape(bytes.fromhex('8b0d')) + b'(....)' + re.escape(bytes.fromhex('d94128d81d')) + b'(....)' +
                    re.escape(bytes.fromhex('dfe0f6c4057a07d905')) + b'....' + re.escape(bytes.fromhex('c3d94128c3')), re.S)
# the pacer's end: fstp [esi+0x2c]; fld [60.0]; fdiv [esi+0x28]  (hooked at the fld)
# the frame counter's getter: mov eax,[game]; mov eax,[eax+0x34]; ret
COUNT = b'\xa1%s\x8b\x40\x34\xc3'
# the lobby's yield: push esi; mov esi,[esp+8]; call <switch>; test esi,esi; jne +9; cmp al,1; jne +0x1c; or eax,-1
YIELD = re.compile(re.escape(bytes.fromhex('568b742408e8')) + b'....' + re.escape(bytes.fromhex('85f675093c01751c83c8ff5ec3')), re.S)
# the scene camera's ease: fild [esp+0xc]; fmul [1/255]; fst [esp+0xc]; fcomp [0.0]  (hooked at the fcomp)
EASE = re.compile(re.escape(bytes.fromhex('db44240cd80d')) + b'....' + re.escape(bytes.fromhex('d954240cd81d')), re.S)
# the third-person camera's distance ease: (fsub [100]; fmul [0.5]), (fsub [6]; push ecx; fmul [0.012]),
# (fsub [esp+0x10]; push ecx; lea eax,[esp+0x2c]; fmul [-0.125]), (fmul st(1); push edx; push ebp; push eax;
# fmul [0.125]). Hooked at each fmul.
CAM_EASES = [  # (pattern, offset of the fmul, the constant before the fmul, the constant multiplied by)
    (re.compile(re.escape(bytes.fromhex('d825')) + b'(....)' + re.escape(bytes.fromhex('d80d')) + b'(....)', re.S), 6, 100.0, 0.5),
    (re.compile(re.escape(bytes.fromhex('d825')) + b'(....)' + re.escape(bytes.fromhex('51d80d')) + b'(....)', re.S), 7, 6.0, 0.012),
    (re.compile(re.escape(bytes.fromhex('d8642410518d44242cd80d')) + b'()(....)', re.S), 9, None, -0.125),
    (re.compile(re.escape(bytes.fromhex('d8c9525550d80d')) + b'()(....)', re.S), 5, None, 0.125),
]
# the zone connection's tick: sub esp,0x10c; push ebx; push esi; push edi; xor bl,bl; call <now>;
# mov esi,[esp+0x11c]; mov edi,eax; test esi,esi
NET = re.compile(re.escape(bytes.fromhex('81ec0c01000053565732dbe8')) + b'....' + re.escape(bytes.fromhex('8bb4241c0100008bf885f6')), re.S)
# its clock's update, once a frame: mov eax,[clock]; mov ecx,[eax+0x10]; mov edx,[eax+4]; push ecx; push edx;
# push 1000; call <elapsed>; mov ecx,[clock]; add esp,0xc; mov [ecx+8],eax
NET_CLOCK = re.compile(re.escape(bytes.fromhex('a1')) + b'(....)' + re.escape(bytes.fromhex('8b48108b5004515268e8030000e8')) +
                       b'....' + re.escape(bytes.fromhex('8b0d')) + rb'\1' + re.escape(bytes.fromhex('83c40c894108')), re.S)
# its wait for the server: mov eax,[n]; xor ecx,ecx; inc eax; cmp eax,3600; mov [n],eax; setge cl; mov eax,ecx; ret
NET_WAIT = re.compile(re.escape(bytes.fromhex('a1')) + b'(....)' + re.escape(bytes.fromhex('33c9403d100e0000a3')) + rb'\1' +
                      re.escape(bytes.fromhex('0f9dc18bc1c3')), re.S)
# the third-person camera's step count: mov [esp+0x18],ebx; call getter; call ftol; test eax,eax; jle; mov ebx,10
CAM_ONCE = [re.compile(re.escape(bytes.fromhex('895c2418e8')) + b'....\xe8....' + re.escape(bytes.fromhex('85c00f8e')) + b'....' +
                       re.escape(bytes.fromhex('bb0a000000')), re.S),
            # and its loop test: mov [esp+0x18],ebp; call getter; call ftol; cmp ebp,eax; jl
            re.compile(re.escape(bytes.fromhex('896c2418e8')) + b'....\xe8....' + re.escape(bytes.fromhex('3be80f8c')), re.S)]
# its counter: fld [g]; fsub [1.0]; fst [g]  (hooked at the fsub)
CAM_TICK = re.compile(re.escape(bytes.fromhex('d905')) + b'(....)' + re.escape(bytes.fromhex('d825')) + b'(....)' +
                      re.escape(bytes.fromhex('d915')) + b'(....)', re.S)
# its swing: fild [n]; add esp,0xc; lea eax,[esp+0x50]; lea ecx,[esp+0x50]; fmul [0.01]; fmul [0.05]  (hooked at the second)
CAM_SWING = re.compile(re.escape(bytes.fromhex('db05')) + b'....' + re.escape(bytes.fromhex('83c40c8d4424508d4c2450d80d')) +
                       b'(....)' + re.escape(bytes.fromhex('d80d')) + b'(....)', re.S)
# its wait: mov eax,[g]; dec eax; mov [g],eax; jns +0xc  (hooked at the store)
CAM_WAIT = re.compile(re.escape(bytes.fromhex('a1')) + b'(....)' + re.escape(bytes.fromhex('48a3')) + b'(....)' +
                      re.escape(bytes.fromhex('790c')), re.S)
# the camera's eases toward the player: call getter; call ftol; test eax,eax; jle; mov ebx|ebp,eax; ...
# push 0x3e800000|0x3e000000 (0.25, 0.125); push reg; call <scale>  (hooked at the call)
LOOK_ONCE = [re.compile(re.escape(bytes.fromhex('e8')) + b'....\xe8....' + re.escape(bytes.fromhex('85c07e')) + b'.' +
                        re.escape(bytes.fromhex(t)), re.S) for t in ('8bd8', '8be8')]
LOOK_K = [re.compile(re.escape(bytes.fromhex('680000803e52e8')), re.S), re.compile(re.escape(bytes.fromhex('680000003e51e8')), re.S)]


def pat(text):
    """A byte pattern from hex: ? any byte, k four bytes captured."""
    out = b''
    for tok in text.split():
        if tok == '?':
            out += b'.'
        elif tok == 'k':
            out += b'(....)'
        else:
            out += re.escape(bytes.fromhex(tok))
    return re.compile(out, re.S)


# Movement gates: a step's length compared with a fixed threshold, made for
# steps of a whole sixtieth or more. (pattern, offset of the compare, its
# constant). Hooked at each compare.
GATES = [
    # the actor's move this frame (sqrt of its length squared) against 0.01
    (pat('d9fa 83c408 d81d k dfe0 f6c405 7a'), 5, 0.01),
    # its speed, then the x and z of the move (made positive), against 0.01
    (pat('d9442414 d81d k dfe0 2500010000'), 4, 0.01),
    (pat('7a02 d9e0 d81d k dfe0 2500410000'), 4, 0.01),
    # the walk-rate sample's length against 0.0001
    (pat('d9542410 d81d k dfe0 f6c405 7a'), 4, 0.0001),
    # the player's move against 0.02 before it is marked as moved (+0xf8)
    (pat('dec1 d9fa d81d k dfe0 2500410000 ? ? c686f800000001'), 4, 0.02),
]
# The player's gravity walk: its move against 0.01 by fcom, which keeps it on
# the x87 stack (hooked at the fcom and at the add after, to put it back):
# fcom [0.01]; add esp,0x20; fnstsw ax
GATE_KEEP = pat('d815 k 83c420 dfe0 2500410000')
# Loops that step something per sixtieth: "for each sixtieth of the delta"
# (t = dt; do {...; t -= 1} while t > 0, or n = (int)dt; for i < n). A
# fraction runs such a float loop once, so above 60 fps it steps once a frame,
# too fast. The (int) loop steps on whole sixtieths only, unevenly. The host
# runs these once a frame (frame_once_sites: the getter returns 1) and makes
# the step one for the frame's length (hooks below).
VEC_SCALE = pat('8b442404 d9442408 d808 d918 d9442408 d84804 d95804 d9442408'
                ' d84808 d95808 c3')
VEC_ADD = pat('8b442404 8b4c2408 d900 d801 d918 d94104 d84004 d95804 d94108'
              ' d84008 d95808 c3')
VEC_LERP = pat('d905 k d8642410 8b44240c 8b4c2408 8b542404')
# Other actors' moves toward the server's position: a step of (target -
# position) / R a sixtieth, R the sixtieths left (a short at +0xf0, down by
# whole sixtieths). Hooked after each fild R.
# movsx ebp,[esi+0xf0]; mov [esp+0x18],ebp; call getter; call ftol;
# cmp ebp,eax; jle; fild [esp+0x18]
REMOTE1 = pat('0fbfaef0000000 896c2418 e8 ? ? ? ? e8 ? ? ? ? 3be8 7e ?'
              ' db442418')
# movsx ecx,ax; mov [esp+0x18],ecx; fild [esp+0x18]; fld [esi+0x24];
# fsub [esi+4]
REMOTE2 = pat('0fbfc8 894c2418 db442418 d94624 d86604')
# Counters stepped once a drawn frame (+1 each draw), hooked where the step
# is about to be stored or masked: (hook name, pattern, offset of the hook).
# Optional, as a group.
TICKS = [
    # a mount's load wait: inc eax; mov [esi+0x1cc],eax; mov ecx,[esi+0xa4]
    ('frame_tick_mount', pat('40 8986cc010000 8b8ea4000000'), 1),
    # a trust's emote (weapon hidden): mov ecx,[esi+0x1cc]; inc ecx;
    # test bl,bl; mov [esi+0x1cc],ecx
    ('frame_tick_emote', pat('8b8ecc010000 41 84db 898ecc010000'), 9),
    # the chat caret's blink, a cycle of 26 at [esi+0x20]
    ('frame_tick_caret', pat('8b4620 83f819 c644241000 7c09 c7462000000000'
                             ' eb0e 83f80a 7c05 c644241001 40 894620'), 0x21),
    # menu cursors, cycles of 24: inc ax, then and eax,0xffff (two),
    # inc [esi+0x1c], inc eax
    ('frame_tick_menu1', pat('668b452c c1e802 99 f7fe 8b01 8b0c90 e8 ? ? ? ?'
                             ' 668b452c b918000000 6640'), 0x20),
    ('frame_tick_menu2', pat('668b86c2020000 03d3 b906000000 c1e802 52 99'
                             ' f7f9 8b07 8b0c90 e8 ? ? ? ? 668b86c2020000'
                             ' b918000000 6640'), 0x2e),
    ('frame_tick_menu3', pat('8b461c 83c206 bf06000000 52 33d2 c1e802 f7f7'
                             ' 8b01 8b0c90 e8 ? ? ? ? ff461c'), 0x20),
    ('frame_tick_menu4', pat('8b462c bf06000000 99 83e203 8b09 03c2 c1f802'
                             ' 99 f7ff 8b0c91 e8 ? ? ? ? 8b462c 5f 40'
                             ' 89462c'), 0x23),
    # the network icon's frame: inc esi; mov [counter],esi
    ('frame_tick_net', pat('c1e81f 03d0 bb0b000000 8bc6 2bda 99 f7fb 46'
                           ' 8935'), 0x12),
]
# The help desk's polls: n = (int)(dt * 0.5), hooked at mov edi,eax after
# _ftol. Two.
POLLS = pat('515657 e8 ? ? ? ? d80d k e8 ? ? ? ? 8bf8 33f6 85ff 7e')
# The character preview's turn, a fixed angle a draw: fsub [k]; jmp;
# fadd [k]; fstp [esp+0x40]. Yaw and pitch.
TURNS = pat('d825 k eb06 d805 ? ? ? ? d95c2440')
# Cloth wind's gust, down by 0.01 a draw: fld [esi+0x134]; fsub [k];
# fst [esi+0x134]; fcomp
WIND = pat('d98634010000 d825 k d99634010000 d81d')
# Blends toward a target by min(dt * k, 1) a frame (the sun's light, two
# shadow directions): call getter; fmul [k]; fst [esp+x]; fcomp [1.0].
# Hooked at the fmul.
BLENDS = pat('e8 k d80d k d95424 ? d81d k')
# The walk animation's rate, kept as old * a + new * (1 - a) a frame:
# fmul [a]; fxch; fmul [1 - a]; faddp
EMA = pat('d80d k d9c9 d80d k dec1')
# The shutdown's stages each wait up to 900 frames (30 s at 30 fps), the
# count at +0x24 down by 1 a frame: mov eax,[esi+0x24]; test eax,eax;
# lea ecx|edx,[eax-1]; mov [esi+0x24],ecx|edx; je. Hooked at the store.
QUIT_WAITS = [pat('8b4624 85c0 8d48ff 894e24 74'),
              pat('8b4624 85c0 8d50ff 895624 74')]
PACE = re.compile(re.escape(bytes.fromhex('d95e2cd905')) + b'(....)' + re.escape(bytes.fromhex('d87628')), re.S)


def die(msg):
    raise SystemExit('frame_sites: ' + msg)


ESP_REF = re.compile(r'\[esp(?: \+ (0x[0-9a-f]+|\d+))?\]')


def esp_slot(op):
    """The offset of a dword local ([esp + x]), else None."""
    m = ESP_REF.fullmatch(op[len('dword ptr '):]) if op.startswith('dword ptr ') else None
    return int(m.group(1) or '0', 0) if m else None


_pops = {}


def callee_pops(md, read, va):
    """The bytes of arguments a callee pops (its ret n), 0 when it leaves them to the caller."""
    if va not in _pops:
        insn = next((i for i in md.disasm(read(va, 0x4000), va) if i.mnemonic == 'ret'), None)
        _pops[va] = int(insn.op_str, 16) if insn and insn.op_str else 0
    return _pops[va]


def reloads(md, read, spill, at, slot, ftol, getters):
    """Classifies a delta stored into a local ([esp + slot]) by fstp at spill.

    Returns 'int' when every later load of it in the function is truncated
    into integer state, else 'float'. CheckContactActor stores the delta this
    way and later takes whole frames off its contact counter: n -= (int)dt.

    Walks linearly from the store to the function's end, tracking how far esp
    has moved (push, pop, sub/add esp, a callee's ret n). The offset carries
    over a forward branch to its target. After a ret or jmp it is unknown
    until such a target. Any other use of the slot (read whole, address
    taken) counts as float.
    """
    depth, known, at_target, found = 0, True, {}, []
    end = at + 0x1000
    while at < end:
        insn = next(md.disasm(read(at, 16), at), None)
        if insn is None:
            break
        m, ops, nxt = insn.mnemonic, insn.op_str, at + insn.size
        if at in at_target:
            depth, known = at_target[at], True
        if known:
            if any(int(r or '0', 0) == slot + depth for r in ESP_REF.findall(ops)):
                if m != 'fld':
                    return 'float', 'the stored delta used at %#x' % at
                found.append((at,) + classify(md, read, nxt, ftol, getters, spills=False))
            if m == 'push':
                depth += 4
            elif m == 'pop':
                depth -= 4
            elif m in ('sub', 'add') and ops.startswith('esp, '):
                depth += int(ops[5:], 0) * (1 if m == 'sub' else -1)
            elif m == 'call' and ops.startswith('0x'):
                depth -= callee_pops(md, read, int(ops, 16))
            elif m.startswith('j') and ops.startswith('0x') and int(ops, 16) > at:
                at_target.setdefault(int(ops, 16), depth)
        if m == 'ret' or m == 'jmp':
            known = False
            if read(nxt, 1) in (b'\x90', b'\xcc') and not any(t > at for t in at_target):
                break  # the function's end: padding after it, no branch past it
        at = nxt
    if not found:
        return 'float', 'stored at %#x, not loaded back' % spill
    floats = [f for f in found if f[1] != 'int']
    if floats:
        return 'float', 'stored at %#x, loaded back as a float at %#x' % (spill, floats[0][0])
    return 'int', 'stored at %#x, truncated at %s' % (spill, ', '.join('%#x' % f[0] for f in found))


def classify(md, read, ret, ftol, getters, spills=True):
    """'int' when the caller truncates the delta into an integer, 'float' otherwise, and why. With spills,
    the delta stored whole into a local is followed to where it is loaded back (reloads)."""
    stack = ['dt']  # x87 stack, top first: 'dt' for the delta or a value made from it
    at, steps = ret, 0
    while steps < 40:
        insn = next(md.disasm(read(at, 16), at), None)
        if insn is None:
            return 'float', 'undecodable at %#x' % at
        steps += 1
        m, ops = insn.mnemonic, insn.op_str
        nxt = at + insn.size
        if m == 'call':
            if ops == hex(ftol):
                return ('int', 'ftol at %#x' % at) if stack and stack[0] == 'dt' else ('float', 'ftol of another value')
            if ops in getters:  # another delta: the top was used up as a float before
                return 'float', 'call at %#x' % at
            return 'float', 'call at %#x' % at
        if m == 'jmp' and ops.startswith('0x'):
            at = int(ops, 16)
            continue
        if m.startswith('j') or m == 'ret':
            return 'float', '%s at %#x' % (m, at)
        if not m.startswith('f'):
            at = nxt  # integer work in between (mov, lea, push, movsx...)
            continue
        two = [o.strip() for o in ops.split(',')] if ops else []
        mem = any('ptr' in o for o in two)
        if m in ('fld', 'fild', 'fldz', 'fld1'):
            src = 'other'
            if m == 'fld' and two and two[0].startswith('st('):
                i = int(two[0][3])
                src = stack[i] if i < len(stack) else 'other'
            stack.insert(0, src)
        elif m in ('fst', 'fstp', 'fist', 'fistp'):
            if two and two[0].startswith('st('):  # fstp st(i): st(i) = st0, pop
                i = int(two[0][3])
                if i < len(stack):
                    stack[i] = stack[0]
                if m == 'fstp':
                    stack.pop(0)
            else:
                if stack and stack[0] == 'dt':
                    x = esp_slot(two[0]) if m == 'fstp' and spills else None
                    if x is not None and stack.count('dt') == 1:
                        return reloads(md, read, at, nxt, x, ftol, getters)
                    return 'float', '%s at %#x' % (m, at)
                if m in ('fstp', 'fistp'):
                    stack.pop(0)
        elif m == 'fxch':
            i = int(two[0][3]) if two else 1
            if i < len(stack):
                stack[0], stack[i] = stack[i], stack[0]
        elif m in ('fcom', 'fcomp', 'fcompp', 'fucom', 'fucomp', 'fucompp', 'ftst', 'fcomi', 'fcomip', 'fucomi', 'fucomip'):
            return 'float', '%s at %#x' % (m, at)
        elif m in ('fchs', 'fabs', 'frndint', 'fsqrt', 'fsin', 'fcos'):
            pass
        elif re.match(r'^fi?(add|sub|subr|mul|div|divr)p?$', m):
            if mem or not two:  # st0 op= mem, or the p form with no operands: st1 op= st0, pop
                if not two:
                    if len(stack) >= 2:
                        stack[1] = 'dt' if 'dt' in stack[:2] else 'other'
                    stack.pop(0)
            else:
                regs = [int(o[3]) if o.startswith('st(') else 0 for o in two]
                if len(regs) == 2:
                    d, s = regs
                else:  # one operand: st0 op= st(i), or the p form's st(i) op= st0, pop
                    d, s = (regs[0], 0) if m.endswith('p') else (0, regs[0])
                if max(d, s) < len(stack):
                    stack[d] = 'dt' if 'dt' in (stack[d], stack[s]) else 'other'
                if m.endswith('p'):
                    stack.pop(0)
        elif m == 'fnstsw' or m == 'fstsw':
            pass
        else:
            return 'float', 'unhandled %s at %#x' % (m, at)
        if 'dt' not in stack:
            return 'float', 'delta used up at %#x' % at
        at = nxt
    return 'float', 'too long'


def optional_hooks(img, lo, hi, base, getters):
    """The hooks a build can go without: each group whole, or left out."""
    def f32(raw):  # a float constant's value from its address's bytes
        va = struct.unpack('<I', raw)[0]
        return struct.unpack('<f', img[va - base:va - base + 4])[0]

    def hits(rx, off=0, k=None, group=1):
        return [base + lo + m.start() + off for m in rx.finditer(img[lo:hi])
                if k is None or abs(f32(m.group(group)) - k) < 1e-6]

    def want(name, found, n, hooks):
        if len(found) == n:
            return True
        print(f'frame_sites: {name}: {len(found)} matches, want {n}; '
              f'{hooks} not written')
        return False

    out = {}
    gates = sorted(a for rx, off, k in GATES for a in hits(rx, off, k))
    keeps = hits(GATE_KEEP, 0, 0.01)
    if want('movement gates', gates, 6, 'frame_gate*') and \
            want('movement gate kept', keeps, 1, 'frame_gate*'):
        for i, a in enumerate(gates + keeps):
            out[f'frame_gate{i + 1}'] = a
        out['frame_gate_back'] = keeps[0] + 6

    remotes = hits(REMOTE1, 0x1d) + hits(REMOTE2, 0xb)
    if want('actor moves', remotes, 2, 'frame_remote*'):
        for i, a in enumerate(remotes):
            out[f'frame_remote{i + 1}'] = a

    blends = [a + 5 for a in hits(BLENDS, 0, 1.0, 3)
              if a + 5 + struct.unpack('<i', img[a + 1 - base:a + 5 - base])[0]
              in getters]
    if want('blends', blends, 3, 'frame_blend*'):
        for i, a in enumerate(blends):
            out[f'frame_blend{i + 1}'] = a

    emas = [base + lo + m.start() for m in EMA.finditer(img[lo:hi])
            if abs(f32(m.group(1)) + f32(m.group(2)) - 1.0) < 1e-6]
    if want('walk rate', emas, 1, 'frame_ema*'):
        out['frame_ema_keep'], out['frame_ema_take'] = emas[0], emas[0] + 8

    quits = [hits(rx, 8) for rx in QUIT_WAITS]
    if all(want('shutdown wait', q, 1, 'frame_quit*') for q in quits):
        for i, q in enumerate(quits):
            out[f'frame_quit{i + 1}'] = q[0]

    draws = {name: hits(rx, off) for name, rx, off in TICKS}
    if all(want(name, v, 1, 'frame_tick*') for name, v in draws.items()):
        out.update({name: v[0] for name, v in draws.items()})

    polls = hits(POLLS, 0x13, 0.5)
    if want('help desk polls', polls, 2, 'frame_poll*'):
        for i, a in enumerate(polls):
            out[f'frame_poll{i + 1}'] = a

    turns = hits(TURNS, 0, math.radians(6))
    if want('preview turns', turns, 2, 'frame_turn*'):
        for i, a in enumerate(turns):
            out[f'frame_turn_sub{i + 1}'] = a
            out[f'frame_turn_add{i + 1}'] = a + 8

    winds = hits(WIND, 6, 0.01)
    if want('wind gust', winds, 1, 'frame_wind'):
        out['frame_wind'] = winds[0]
    return {k: f'0x{v:08x}' for k, v in out.items()}


def smooth_loops(img, lo, hi, base, getters, ftol):
    """The per-sixtieth loops (VEC_SCALE above).

    Returns frame_once_sites and their hooks, or None if any is missing.
    """
    def read(va, n):
        return img[va - base:va - base + n]

    def f32(va):
        return struct.unpack('<f', read(va, 4))[0]

    def target(call):  # an e8 call's target
        return call + 5 + struct.unpack('<i', read(call + 1, 4))[0]

    def calls(start, end, fn):
        """e8 calls to fn (an address, or a set of them) in [start, end)."""
        fns = fn if isinstance(fn, set) else {fn}
        return [a for a in range(start, end)
                if read(a, 1) == b'\xe8' and target(a) in fns]

    def find(rx, check=lambda m: True):
        return [m for m in rx.finditer(img[lo:hi]) if check(m)]

    def at(m, off=0):
        return base + lo + m.start() + off

    def got(m):  # the match follows a call to a getter
        return target(at(m) - 5) in getters

    def one(name, hits):
        if len(hits) != 1:
            print(f'frame_sites: {name}: {len(hits)} matches, want 1; '
                  'the smooth loops not written')
            raise LookupError
        return hits[0]

    def k_is(m, group, k):
        return abs(f32(struct.unpack('<I', m.group(group))[0]) - k) < 1e-6

    def hx(va):
        return f'0x{va:08x}'

    try:
        scale = at(one('vector scale', find(VEC_SCALE)))
        add = {at(m) for m in find(VEC_ADD)}  # (two copies)
        if not add:
            one('vector add', [])
        lerp = at(one('vector blend',
                      find(VEC_LERP, lambda m: k_is(m, 1, 1.0))))
        once, hooks = [], {}
        # an actor's drawn position, an eighth of the way to its real one a
        # sixtieth (x, y, z): t = dt; fst [esp+8]; fcomp [0]; ...
        # fld [esp+0x1c]; fmul [0.125]; ... fmul [0.125]; ... fmul [0.125]
        rx = pat('d944241c d80d k 83c40c d95c2410 d9442414 d80d k d95c2414'
                 ' d9442418 d80d k')
        m = one('actor position blend', find(
            rx, lambda m: all(k_is(m, i, 0.125) for i in (1, 2, 3))))
        g = [c for c in calls(at(m) - 0x40, at(m), getters[0])
             if read(c + 5, 4) == bytes.fromhex('d9542408')]
        once.append(one('actor position blend count', g) + 5)
        hooks.update(frame_kmul1=hx(at(m, 4)), frame_kmul2=hx(at(m, 0x15)),
                     frame_kmul3=hx(at(m, 0x23)))
        # an actor's heading, k (from its turn rate, in ebp) of the way a
        # sixtieth, two of them: call getter; fst [esp+0x10]; fcomp [0];
        # ...; jne; mov ebp,[esp+0x14]; ... push ebp; push ecx; call scale
        rx = pat('d9542410 d81d ? ? ? ? dfe0 2500410000 0f85 ? ? ? ?'
                 ' 8b6c2414')
        heads = [at(m) for m in find(rx, got)]
        if len(heads) != 2:
            one('actor heading blend', heads + heads)  # (reports the count)
        for i, h in enumerate(heads):
            # push ebp; push reg; call scale
            c = one('actor heading scale',
                    [a for a in calls(h, h + 0x140, scale)
                     if read(a - 2, 1) == b'\x55'])
            once.append(h)
            hooks[f'frame_karg{i + 1}'] = hx(c)
        # another actor turn, an eighth a sixtieth: call getter;
        # fst [esp+0xc]; ...; push edi; lea edi,[esi+0x744]
        rx = pat('d954240c d81d ? ? ? ? dfe0 2500410000 0f85 ? ? ? ?'
                 ' 57 8dbe44070000')
        h = one('actor turn blend', [at(m) for m in find(rx, got)])
        c = one('actor turn scale',
                [a for a in calls(h, h + 0xa0, scale)
                 if read(a - 6, 5) == bytes.fromhex('680000003e')])
        once.append(h)
        hooks['frame_karg3'] = hx(c)
        # first person, the camera an eighth of the way to the eye a
        # sixtieth, two loops: xor edi,edi; call getter; call ftol;
        # test eax,eax; jle; lea; push 0.125; push; call scale; ...
        # inc edi; call getter; call ftol; cmp edi,eax; jl
        rx = pat('33ff e8 ? ? ? ? e8 ? ? ? ? 85c0 7e ? 8d ? ? ? 680000003e ?'
                 ' e8')
        fps = [at(m) for m in find(rx)
               if target(at(m, 2)) in getters and target(at(m, 7)) == ftol
               and target(at(m, 0x1a)) == scale]
        if len(fps) != 2:
            one('first-person blend', fps + fps)
        for i, f in enumerate(fps):
            again = [c + 5 for c in calls(f + 0x1f, f + 0x60, getters[0])
                     if read(c - 1, 1) == b'\x47' and target(c + 5) == ftol]
            once += [f + 7, one('first-person blend count', again)]
            hooks[f'frame_karg{i + 4}'] = hx(f + 0x1a)
        # the lock-on camera, a quarter of the way a sixtieth, its count
        # kept on the x87 stack: call getter; fcom [0]; ...; fld [esp+0x10];
        # fld [esp+0x20]; fld [0.25]; fmul st(1)
        rx = pat('d815 ? ? ? ? dfe0 2500410000 ? ? d9442410 d9442420 d905 k'
                 ' d8c9')
        m = one('lock-on blend',
                find(rx, lambda m: k_is(m, 1, 0.25) and got(m)))
        once.append(at(m))
        hooks['frame_kst'] = hx(at(m, 0x1d))
        # a model's direction, blended toward another, keeping 1/32 of its
        # own a sixtieth: call getter; fst [esp+0x10]; ...; push 1/32; push;
        # push; push; call blend
        rx = pat('d9542410 d81d ? ? ? ? dfe0 2500410000 ? ? 8d4c241c'
                 ' 680000003d')
        h = one('model direction blend', [at(m) for m in find(rx, got)])
        once.append(h)
        hooks['frame_klerp'] = hx(one('model direction blend call',
                                      calls(h, h + 0x40, lerp)))
        # two things moved by a velocity a sixtieth, their own timer down by
        # the delta first: call getter; fld [esi+0x144];
        # mov eax,[esi+0x144]; fsub st(1); ... fst [esp+0xc] (the count).
        # call getter; fld [edi+0x118]; fsub st(1); fst [esp+8]; ...;
        # fst [esp+8] (the count, after 0x14)
        loops = (('d98644010000 8b8644010000 d8e1', 'd954240c'),
                 ('d98718010000 d8e1 d9542408', 'd9542408'))
        for i, (head, count) in enumerate(loops):
            h = one('velocity loop', [at(m) for m in find(pat(head), got)])
            # the last such store
            n = [a for a in range(h + 0x14, h + 0x30)
                 if read(a, 4) == bytes.fromhex(count)]
            # push vel; push edi (the position)
            step = [c + 5 for c in calls(h, h + 0xd0, add)
                    if read(c - 1, 1) == b'\x57']
            hooks[f'frame_vcount{i + 1}'] = hx(one('velocity loop count', n))
            hooks[f'frame_vstep{i + 1}'] = hx(one('velocity loop step', step))
        return sorted(once), hooks
    except LookupError:
        return None


def view_sites(img, lo, hi, base, look1):
    """The camera's update calls and the view matrix's builders.

    Returns ({frame_view1..3}, {frame_view_get, _set, _keep, _dev}), or
    None when any is missing. look1 is frame_look1, inside the
    third-person camera's update.
    """
    def read(va, n):
        return img[va - base:va - base + n]

    def target(call):  # an e8 call's target
        return call + 5 + struct.unpack('<i', read(call + 1, 4))[0]

    def hx(va):
        return f'0x{va:08x}'

    # push esi; call (the actor's camera); mov ecx,eax; call (its update)
    calls = [base + lo + m.start() + 8
             for m in pat('56 e8 ? ? ? ? 8bc8 e8').finditer(img[lo:hi])]
    third = [c for c in calls if 0 <= look1 - target(c) < 0x800]
    v1 = [c + 5 for c in third
          if read(c + 5, 12)[:3] == bytes.fromhex('8bcee8')
          and read(c + 12, 5) == bytes.fromhex('5e83c418c3')]
    v3 = [c + 5 for c in third if read(c + 5, 1) == b'\xe8']
    if len(v1) != 1 or len(v3) != 1:
        print(f'frame_sites: camera update calls: {len(v1)}/{len(v3)} '
              'matches, want 1/1; the view hooks not written')
        return None
    # first person: in the same function, its own update
    v2 = [c + 5 for c in calls
          if 0 < v1[0] - c < 0x100 and target(c) != target(v1[0] - 5)
          and read(c + 5, 3) == bytes.fromhex('8bcee8')]
    # the view's build: m = cam->get(); dev->set(2, m); keep(*m)
    rx = pat('e8 k 8b0d k 8bf0 56 6a02 e8 k 83ec40 b910000000 8bfc f3a5'
             ' e8 k 83c440')
    builds = list(rx.finditer(img[lo:hi]))
    if len(v2) != 1 or len(builds) != 1:
        print(f'frame_sites: first-person update / view build: {len(v2)}/'
              f'{len(builds)} matches, want 1/1; the view hooks not written')
        return None
    m = builds[0]
    at = base + lo + m.start()
    hooks = {'frame_view1': hx(v1[0]), 'frame_view2': hx(v2[0]),
             'frame_view3': hx(v3[0])}
    addrs = {'frame_view_get': hx(target(at)),
             'frame_view_dev': hx(struct.unpack('<I', m.group(2))[0]),
             'frame_view_set': hx(target(at + 0x10)),
             'frame_view_keep': hx(target(at + 0x21))}
    return hooks, addrs


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--dry-run', action='store_true', help='print, do not write recomp/meta/builds.json')
    ap.add_argument('--list', action='store_true', help='print every caller and how it was classified')
    args = ap.parse_args()
    build = buildinfo.current()
    pe = pefile.PE(IMAGE, fast_load=True)
    base = pe.OPTIONAL_HEADER.ImageBase
    img = pe.get_memory_mapped_image()
    text = next(s for s in pe.sections if s.Name.rstrip(b'\0') == b'.text')
    lo, hi = text.VirtualAddress, text.VirtualAddress + text.Misc_VirtualSize
    ftol = int(build['crt']['ftol'], 16)

    def read(va, n):
        return img[va - base:va - base + n]

    getters = [base + lo + m.start() for m in GETTER.finditer(img[lo:hi])]
    if len(getters) != 2:
        die('delta getters: %d matches, want 2' % len(getters))
    games = {read(g + 2, 4) for g in getters}
    if len(games) != 1:
        die('the getters read different globals')
    game = games.pop()
    counts_at = [base + lo + m.start() for m in re.finditer(re.escape(COUNT % game), img[lo:hi])]
    if len(counts_at) != 1:
        die('frame counter getter: %d matches, want 1' % len(counts_at))
    yields = [base + lo + m.start() for m in YIELD.finditer(img[lo:hi])]
    if len(yields) != 1:
        die('lobby yield: %d matches, want 1' % len(yields))
    eases = [base + lo + m.start() + 14 for m in EASE.finditer(img[lo:hi])]
    if len(eases) != 1:
        die('scene camera ease: %d matches, want 1' % len(eases))
    def f32(va):
        return struct.unpack('<f', read(va, 4))[0]
    cams = []
    for rx, off, before, k in CAM_EASES:
        hits = []
        for m in rx.finditer(img[lo:hi]):
            if before is not None and abs(f32(struct.unpack('<I', m.group(1))[0]) - before) > 1e-6:
                continue
            if abs(f32(struct.unpack('<I', m.group(2))[0]) - k) > 1e-6:
                continue
            hits.append(base + lo + m.start() + off)
        if len(hits) != 1:
            die('camera distance ease (%g): %d matches, want 1' % (k, len(hits)))
        cams.append(hits[0])
    once = []
    for rx in CAM_ONCE:
        hits = []
        for m in rx.finditer(img[lo:hi]):
            at = base + lo + m.start()
            call1 = at + 9 + struct.unpack('<i', read(at + 5, 4))[0]
            call2 = at + 14 + struct.unpack('<i', read(at + 10, 4))[0]
            if call1 in getters and call2 == ftol and (not once or 0 < at - once[0] < 0x600):
                hits.append(at + 9)
        if len(hits) != 1:
            die('third-person camera step count: %d matches, want 1' % len(hits))
        once.append(hits[0])
    ticks = [base + lo + m.start() + 6 for m in CAM_TICK.finditer(img[lo:hi])
             if m.group(1) == m.group(3) and abs(f32(struct.unpack('<I', m.group(2))[0]) - 1.0) < 1e-9 and
             base + lo + m.start() + 6 - once[0] in range(0, 0x40)]
    if len(ticks) != 1:
        die('third-person camera counter: %d matches, want 1' % len(ticks))
    swings = [base + lo + m.start() + 0x17 for m in CAM_SWING.finditer(img[lo:hi])
              if abs(f32(struct.unpack('<I', m.group(1))[0]) - 0.01) < 1e-9 and abs(f32(struct.unpack('<I', m.group(2))[0]) - 0.05) < 1e-9]
    if len(swings) != 1:
        die('third-person camera swing: %d matches, want 1' % len(swings))
    waits_cam = [base + lo + m.start() + 6 for m in CAM_WAIT.finditer(img[lo:hi])
                 if m.group(1) == m.group(2) and 0 < base + lo + m.start() - once[0] < 0x400]
    if len(waits_cam) != 1:
        die('third-person camera wait: %d matches, want 1' % len(waits_cam))
    look_once, look_k = [], []
    for rx, kx in zip(LOOK_ONCE, LOOK_K):
        hits = []
        for m in rx.finditer(img[lo:hi]):
            at = base + lo + m.start()
            call1 = at + 5 + struct.unpack('<i', read(at + 1, 4))[0]
            call2 = at + 10 + struct.unpack('<i', read(at + 6, 4))[0]
            if call1 in getters and call2 == ftol and 0x1000 > abs(at - once[0]):
                hits.append(at + 5)
        ks = [base + lo + m.start() + 6 for m in kx.finditer(img[lo:hi]) if hits and 0 < base + lo + m.start() - hits[0] < 0x60]
        if len(hits) != 1 or len(ks) != 1:
            die('camera ease toward the player: %d/%d matches, want 1/1' % (len(hits), len(ks)))
        look_once.append(hits[0]), look_k.append(ks[0])
    nets = [base + lo + m.start() for m in NET.finditer(img[lo:hi])]
    if len(nets) != 1:
        die('zone connection tick: %d matches, want 1' % len(nets))
    clocks = [struct.unpack('<I', m.group(1))[0] for m in NET_CLOCK.finditer(img[lo:hi])]
    if len(clocks) != 1:
        die('zone connection clock: %d matches, want 1' % len(clocks))
    # (a function of its own: padding or a ret before it). Optional: without it frame.c says an uncapped
    # zone change can time out, and the rest still runs
    net_waits = [base + lo + m.start() for m in NET_WAIT.finditer(img[lo:hi]) if img[lo + m.start() - 1] in (0x90, 0xcc, 0xc3)]
    if len(net_waits) != 1:
        print('frame_sites: wait for the server: %d matches, want 1; frame_net_wait not written (one already in '
              'recomp/meta/builds.json is kept: check it by hand)' % len(net_waits))
    paces = [base + lo + m.start() + 3 for m in PACE.finditer(img[lo:hi])]
    if len(paces) != 1:
        die('frame pacer: %d matches, want 1' % len(paces))
    if struct.unpack('<f', read(struct.unpack('<I', read(paces[0] + 2, 4))[0], 4))[0] != 60.0:
        die('frame pacer at %#x: not 60 over the delta' % paces[0])

    hooks = optional_hooks(img, lo, hi, base, getters)
    loops = smooth_loops(img, lo, hi, base, getters, ftol)

    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    names = {hex(g) for g in getters}
    sites, counts, tails = [], {'int': 0, 'float': 0}, 0
    md.skipdata = True  # a linear sweep over .text: data in it is skipped, not the end
    for insn in md.disasm(bytes(img[lo:hi]), base + lo):
        if insn.mnemonic not in ('call', 'jmp') or insn.op_str not in names:
            continue
        if insn.mnemonic == 'jmp':
            tails += 1  # a tail call: its caller's caller gets the delta; left as a float
            continue
        ret = insn.address + insn.size
        kind, why = classify(md, read, ret, ftol, names)
        counts[kind] += 1
        if kind == 'int':
            sites.append(ret)
        if args.list:
            print('%08x %-5s %s' % (ret, kind, why))
    waits = []
    for insn in md.disasm(bytes(img[lo:hi]), base + lo):
        if insn.mnemonic != 'call' or insn.op_str != hex(yields[0]):
            continue
        ret = insn.address + insn.size
        body = list(md.disasm(read(ret, 48), ret))[:8]
        for j, b in enumerate(body):
            if b.mnemonic == 'call':
                break
            if b.mnemonic in ('jne', 'jl', 'jb') and b.op_str.startswith('0x') and insn.address - 8 <= int(b.op_str, 16) <= insn.address:
                if any(x.mnemonic in ('dec', 'inc') for x in body[:j]):
                    waits.append(ret)
                break
    if not waits:
        die('lobby yield: no counted waits')
    print('frame_sites: getters %s, pacer hook %#x; %d callers truncate the delta, %d keep it as a float, %d tail calls'
          % (', '.join('%#x' % g for g in getters), paces[0], counts['int'], counts['float'], tails))
    out = {
        'hooks': dict({'frame_pace': '0x%08x' % paces[0], 'frame_ease': '0x%08x' % eases[0]},
                      **{'frame_cam%d' % (i + 1): '0x%08x' % a for i, a in enumerate(cams)},
                      frame_cam_tick='0x%08x' % ticks[0], frame_cam_swing='0x%08x' % swings[0],
                      frame_cam_wait='0x%08x' % waits_cam[0],
                      frame_look1='0x%08x' % look_k[0], frame_look2='0x%08x' % look_k[1]),
        'frame_look_once': ['0x%08x' % a for a in look_once],
        'frame_cam_once': ['0x%08x' % a for a in once],
        'wraps': {'frame_dt': '0x%08x' % getters[0], 'frame_dt2': '0x%08x' % getters[1],
                  'frame_count': '0x%08x' % counts_at[0], 'frame_yield': '0x%08x' % yields[0],
                  'frame_net': '0x%08x' % nets[0]},
        'frame_int_sites': ['0x%08x' % s for s in sites],
        'frame_wait_sites': ['0x%08x' % s for s in waits],
        'frame_net_clock': '0x%08x' % clocks[0],
    }
    out['hooks'].update(hooks)
    view = view_sites(img, lo, hi, base, look_k[0])
    if view:
        out['hooks'].update(view[0])
        out['addresses'] = view[1]
    if loops:
        out['frame_once_sites'] = [f'0x{a:08x}' for a in loops[0]]
        out['hooks'].update(loops[1])
    if len(net_waits) == 1:
        out['wraps']['frame_net_wait'] = '0x%08x' % net_waits[0]
    if args.dry_run:
        print(json.dumps(out, indent=2))
        return
    with open(buildinfo.BUILDS) as f:
        meta = json.load(f)
    b = meta['builds'][build['build']]
    for section, values in out.items():
        if isinstance(values, dict):
            b.setdefault(section, {}).update(values)
        else:
            b[section] = values
    with open(buildinfo.BUILDS, 'w') as f:
        json.dump(meta, f, indent=2)
        f.write('\n')
    print('frame_sites: wrote build %s in %s' % (build['build'], os.path.relpath(buildinfo.BUILDS, buildinfo.ROOT)))


if __name__ == '__main__':
    main()
