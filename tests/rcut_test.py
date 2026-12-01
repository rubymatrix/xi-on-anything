"""Writes the C of the recompiler cuts test (tests/rcut_test.c).

Each case is a small function, translated twice by the recompiler's
FunctionTranslator with the Wii cuts: without the three below ("plain") and
with them ("cut"):

  XI_RECOMP_FRCW   each x87 result as it is (guest.h fr_keep), not by the
                   precision control's test, and a check (RT_FCW_GUARD)
                   after each fldcw, fldenv and frstor. Cases: every
                   arithmetic form on memory and on the stack, chains of
                   products and sums, float and integer stores, the game's
                   save, truncate and restore of the control word, and a
                   control word loaded by fldcw, fldenv and frstor.
  XI_RECOMP_RDATA  x87 loads and operations on read-only constants as
                   literals. Cases: every form on floats, doubles and
                   integers of every kind, edges and NaNs among them.
  XI_RECOMP_FTOL   a call of _ftol (MSVC's bytes) moves only what _ftol
                   reads and changes. Cases: values on the stack under the
                   converted one, registers live across the call, two calls,
                   a loop, a framed caller, and a caller of a function that
                   calls _ftol.

tests/rcut_test.c runs both on the same state and compares every register,
the flags, the x87 stack and all guest memory. Translation switches come
from the environment: XI_TRANSLATE_WII=1 unless set. With
XI_FTOL_INLINE=1 (part of XI_TRANSLATE_WII) _ftol's calls are inlined and
the FTOL cases test that instead. XI_CUTS_PLAIN=upstream makes "plain" the
translation without any Wii cut (tests/rcut_test.c says what it then leaves
out of the compare).

usage: rcut_test.py OUTDIR   (writes rcut_cases.h and rcut_case_NN.c)
"""
import collections
import contextlib
import io
import os
import struct
import sys

os.environ.setdefault('XI_TRANSLATE_WII', '1')
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(HERE), 'recomp'))

# pylint: disable=wrong-import-position
import capstone  # noqa: E402

import wii_cuts  # noqa: E402
import wii_prepass  # noqa: E402
import x86c  # noqa: E402

BASE = 0x10000000
FTOL = BASE + 0x1000   # _ftol's bytes
MID = BASE + 0x1100    # a function that calls _ftol
MEMA = 0x2000          # operands
MEMC = 0x2100          # a control word, environment or saved state
OUTA = 0x3000          # results
MEMK = 0x4000          # the "read-only data" taken as literals
RET = b'\xc3'
# What the translations need of the runtime, written into the first case
# file. (tests/rcut_test.c defines the rest.)
STUBS = '''volatile uint32_t rt_lock_contended;
unsigned char *rt_guest_base;
uint32_t rt_reloc_delta;
void rt_safepoint(void) {}

'''
UPSTREAM = os.environ.get('XI_CUTS_PLAIN') == 'upstream'


def konst_blob():
    """The words at MEMK: floats, doubles and integers of every kind the
    game's constants are, and the edges."""
    fl = [0.0, -0.0, 1.0, -1.0, 0.5, 255.0, 1 / 255.0, 3.4028234663852886e38,
          1.401298464324817e-45, 1.1754943508222875e-38, float('inf'),
          float('-inf'), 0.1, 1000.0, -2.5, 65536.0]
    blob = b''.join(struct.pack('<f', v) for v in fl)
    # NaNs: quiet, signalling, negative, with a payload
    blob += bytes.fromhex('0000c07f' '0100807f' '0000c0ff' '0100e07f')
    db = [0.0, -0.0, 1.0, 0.5, 1e300, 5e-324, 2.2250738585072014e-308,
          float('inf'), 0.1, -12345.678, 4503599627370496.0,
          1.7976931348623157e308]
    blob += b''.join(struct.pack('<d', v) for v in db)
    blob += bytes.fromhex('000000000000f87f' '010000000000f07f'
                          '0100000000f8ffff')
    ints = [0, 1, -1, 2147483647, -2147483648, 255, 65535, -32768, 32767,
            1000]
    blob += b''.join(struct.pack('<i', v) for v in ints)
    return blob.ljust(0x100, b'\0')


KBLOB = konst_blob()
K_F32 = list(range(0, 80, 4))    # the floats (16 and 4 NaNs)
K_F64 = list(range(80, 200, 8))  # the doubles (12 and 3 NaNs)
K_I32 = list(range(200, 240, 4))  # the integers


def le32(v):
    return struct.pack('<I', v & 0xFFFFFFFF)


def m(op, reg, addr):
    """An instruction with a [disp32] operand: opcode bytes, the modrm reg
    field, the address."""
    return bytes(op) + bytes([(reg << 3) | 5]) + le32(addr)


class Stub:
    """What FunctionTranslator needs of recomp.py's Program, for a small
    code image, with the Wii cuts on (wii_prepass.setup)."""

    def __init__(self, prefix, cut, code, entries, wii=True):
        self.md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
        self.md.detail = True
        self.prefix = prefix
        self.code = code
        self.base = BASE
        self.image = bytes(code)
        self.entries = set(entries)
        self.functions = {}
        self.hooks, self.hooked, self.referenced = {}, set(), set()
        self.relocs, self.switches, self.patches = set(), {}, {}
        self.setjmp, self.setjmp_sites = set(), []
        self.wraps = {}
        self.wii = self.wii_sync = wii
        self.flags_nf = True
        self.flags_calls = x86c.FLAGS_CALLS
        self.flags_entry_live, self.flags_keep_ret = set(), set()
        self.x87_mode, self.regs_mode = 'trim', 'trim'
        self.x87_summaries, self.x87_abi, self.x87_unknown_callees = (
            {}, set(), set())
        self.x87cmp = True
        self.cc_reads, self.cc_keeps = set(), set()
        self.x87cmp_stats = collections.Counter()
        self.frcw = cut
        self.ftol_sum = cut
        self.ftol_entry = self.ftol_regs = None
        self.rdata = cut
        self.rdata_ranges = [(MEMK, MEMK + len(KBLOB))] if cut else []
        self.rdata_relocs, self.rdata_folds = set(), {}
        self.wii_opaque = set()

    def read(self, a, n):
        if MEMK <= a < MEMK + len(KBLOB):
            return KBLOB[a - MEMK:a - MEMK + n]
        o = a - BASE
        return bytes(self.code[o:o + n]).ljust(n, b'\xcc')


def image(case_code, mid_code=None):
    code = bytearray(b'\xcc' * 0x1200)
    code[0:len(case_code)] = case_code
    code[FTOL - BASE:FTOL - BASE + len(x86c.FTOL_BYTES)] = x86c.FTOL_BYTES
    entries = [BASE, FTOL]
    if mid_code is not None:
        code[MID - BASE:MID - BASE + len(mid_code)] = mid_code
        entries.append(MID)
    return bytes(code), entries


def translate(prefix, cut, case_code, mid_code=None):
    """The case's functions as C, through recomp.py's pre-passes. _ftol is
    behind a gate, as recomp.py emits a wrapped function."""
    code, entries = image(case_code, mid_code)
    wii = cut or not UPSTREAM
    ctx = Stub(prefix, cut, code, entries, wii)
    ctx.functions = {BASE: [(BASE, BASE + len(case_code))],
                     FTOL: [(FTOL, FTOL + len(x86c.FTOL_BYTES))]}
    if mid_code is not None:
        ctx.functions[MID] = [(MID, MID + len(mid_code))]
    if wii:
        with contextlib.redirect_stdout(io.StringIO()):
            wii_prepass.run(ctx, {}, '')
    if cut and wii_cuts.x87_class(ctx, FTOL) != (1, -1):
        raise SystemExit('rcut_test.py: _ftol\'s summary is '
                         f'{wii_cuts.x87_class(ctx, FTOL)!r}')
    out = []
    for e in sorted(entries):
        ctx.referenced = set()
        lines = x86c.FunctionTranslator(ctx, e, ctx.functions[e]).translate()
        text = '\n'.join(lines)
        if e == FTOL:
            fn = f'{prefix}{e:08x}'
            text = text.replace(f'void {fn}(Guest* g)',
                                f'void {fn}_body(Guest* g)', 1)
            text += (f'\nvoid {fn}(Guest* g)\n{{\n    if (rt_wrap_ftol) '
                     f'rt_wrap_ftol(g);\n    else {fn}_body(g);\n}}\n')
        out.append(text)
    protos = ''.join(f'void {prefix}{e:08x}(Guest* g);\n'
                     for e in sorted(entries))
    return protos + '\n'.join(out), ctx


# ------------------------------------------------------------ FRCW
LOADS = {'m32': (0xD9, 0), 'm64': (0xDD, 0)}
ARITH_MEM = {'m32': 0xD8, 'm64': 0xDC, 'i32': 0xDA, 'i16': 0xDE}
ARITH = ['add', 'mul', 'x', 'x', 'sub', 'subr', 'div', 'divr']


def fld(kind, addr):
    op, reg = LOADS[kind]
    return m([op], reg, addr)


def fstp64(addr):
    return m([0xDD], 3, addr)


def frcw_cases():
    """(name, code, kind): kind 0 operands at MEMA, 1 a control word at MEMC
    (fldcw), 2 an environment (fldenv), 3 a saved state (frstor)."""
    out = []
    for size in ('m32', 'm64', 'i32', 'i16'):
        for r in (0, 1, 4, 5, 6, 7):
            at = MEMA + 16 + (8 if size == 'm64' else 0)
            code = fld('m64', MEMA) + m([ARITH_MEM[size]], r, at) + \
                fstp64(OUTA) + RET
            out.append((f'f{ARITH[r]} {size}', code, 0))
    pre = fld('m64', MEMA + 8) + fld('m64', MEMA + 32) + fld('m64', MEMA)
    three = fstp64(OUTA) + fstp64(OUTA + 8) + fstp64(OUTA + 16) + RET
    for r in (0, 1, 4, 5, 6, 7):
        for i in (1, 2):
            op = 0xC0 | (r << 3) | i
            out.append((f'f{ARITH[r]} st0,st{i}',
                        pre + bytes([0xD8, op]) + three, 0))
            out.append((f'f{ARITH[r]} st{i},st0',
                        pre + bytes([0xDC, op]) + three, 0))
            out.append((f'f{ARITH[r]}p st{i}', pre + bytes([0xDE, op]) +
                        fstp64(OUTA) + fstp64(OUTA + 8) + RET, 0))
    # a product into a sum (what a fused multiply-add would round once)
    chain = fld('m32', MEMA + 16) + m([0xD8], 1, MEMA + 20) + \
        m([0xD8], 0, MEMA + 24) + fld('m64', MEMA) + bytes([0xDC, 0xC9]) + \
        bytes([0xDE, 0xC1]) + bytes([0xD9, 0xFA])
    out.append(('chain mul add mul addp sqrt', chain + fstp64(OUTA) + RET, 0))
    out.append(('chain to float', chain + m([0xD9], 3, OUTA) + RET, 0))
    out.append(('chain to int', chain + m([0xDB], 3, OUTA) + RET, 0))
    # the game's: save the control word, truncate, fistp, restore
    save = b'\x51\x51' + b'\xd9\x3c\x24' + b'\x8b\x04\x24' + \
        b'\x0d\x00\x0c\x00\x00' + b'\x89\x44\x24\x04' + b'\xd9\x6c\x24\x04'
    body = fld('m64', MEMA) + m([0xDC], 1, MEMA + 8) + m([0xDB], 3, OUTA) + \
        b'\xd9\x2c\x24' + fld('m64', MEMA + 8) + m([0xDC], 1, MEMA) + \
        m([0xDC], 0, MEMA + 8) + fstp64(OUTA + 8) + b'\x59\x59'
    out.append(('save truncate restore', save + body + RET, 0))
    # a control word from memory, then arithmetic under it
    tail = fld('m64', MEMA) + m([0xDC], 1, MEMA + 8) + \
        m([0xDC], 0, MEMA + 32) + fstp64(OUTA) + fld('m32', MEMA + 16) + \
        m([0xD8], 6, MEMA + 20) + m([0xD9], 3, OUTA + 8) + RET
    out.append(('fldcw m16', m([0xD9], 5, MEMC) + tail, 1))
    out.append(('fldenv', m([0xD9], 4, MEMC) + tail, 2))
    out.append(('frstor', m([0xDD], 4, MEMC) + tail, 3))
    return out


# ------------------------------------------------------------ FTOL
def call(frm, to):
    return b'\xe8' + struct.pack('<i', to - (frm + 5))


def ftol_cases():
    """(name, case code, mid code or None, values under the converted
    one)."""
    out = []
    # esi, edi, ebx, ecx, edx (dead after the call), ebp
    regs = b'\xbe\x11\x11\x11\x11' + b'\xbf\x22\x22\x22\x22' + \
        b'\xbb\x33\x33\x33\x33' + b'\x8b\x0d' + le32(MEMA + 40) + \
        b'\x8b\x15' + le32(MEMA + 44) + b'\xbd\x00\x70\x00\x00'
    store = b'\xa3' + le32(OUTA) + b'\x89\x15' + le32(OUTA + 4) + \
        b'\x89\x35' + le32(OUTA + 8) + b'\x89\x3d' + le32(OUTA + 12) + \
        b'\x89\x1d' + le32(OUTA + 16) + b'\x89\x0d' + le32(OUTA + 20) + \
        b'\x89\x2d' + le32(OUTA + 24)
    for depth in range(0, 5):
        pushes = b''.join(fld('m64', MEMA + 8 * (k + 1)) for k in range(depth))
        pops = b''.join(fstp64(OUTA + 32 + 8 * k) for k in range(depth))
        for name, pre in (('regs', regs), ('none', b'')):
            head = pre + pushes + fld('m64', MEMA)
            code = head + call(BASE + len(head), FTOL) + store + pops + RET
            out.append((f'depth {depth}, {name}', code, None, depth))
    # two calls, the second on what the first left under it
    head = regs + fld('m64', MEMA + 8) + fld('m64', MEMA)
    # mov [OUTA+28], esi; inc esi
    c1 = head + call(BASE + len(head), FTOL) + b'\x89\x35' + \
        le32(OUTA + 28) + b'\x46'
    out.append(('two calls', c1 + call(BASE + len(c1), FTOL) + store + RET,
                None, 0))
    # a loop: ecx counts, each turn converts a sum and adds it to esi
    loop_head = b'\xb9\x03\x00\x00\x00' + b'\x31\xf6' + fld('m64', MEMA + 16)
    body = loop_head + b'\xd9\xc0' + m([0xDC], 0, MEMA)  # fld st0; fadd
    body += call(BASE + len(body), FTOL) + b'\x01\xc6' + b'\x49'
    rel = len(loop_head) - (len(body) + 2)
    body += b'\x75' + struct.pack('<b', rel) + fstp64(OUTA + 32) + store + RET
    out.append(('loop', body, None, 0))
    # a framed caller: push ebp; mov ebp, esp; sub esp, 8
    fr = b'\x55\x8b\xec\x83\xec\x08' + b'\x56' + b'\xbe\x44\x44\x44\x44' + \
        m([0xDD], 0, MEMA) + b'\xdd\x5d\xf8' + fld('m64', MEMA + 8) + \
        b'\xdd\x45\xf8'
    fr += call(BASE + len(fr), FTOL) + b'\x89\x45\xfc' + b'\x8b\x45\xfc' + \
        store + fstp64(OUTA + 32) + b'\x5e\xc9' + RET
    out.append(('framed', fr, None, 0))
    # MID converts its argument's square and returns the stack as it found
    # it; the case calls MID with two values on the stack
    mid = b'\x56' + b'\xd9\x44\x24\x08' + b'\xd8\xc8'
    mid += call(MID + len(mid), FTOL) + b'\x5e' + RET
    head = regs + fld('m64', MEMA + 8) + fld('m64', MEMA + 16) + \
        b'\xff\x35' + le32(MEMA + 48)
    case = head + call(BASE + len(head), MID) + b'\x83\xc4\x04' + store + \
        fstp64(OUTA + 32) + fstp64(OUTA + 40) + RET
    out.append(('cascade', case, mid, 2))
    return out


# ------------------------------------------------------------ RDATA
def rdata_cases():
    """(name, code): x87 operations and loads on the words at MEMK."""
    out = []
    pick = [0, 4, 12, 20, 24, 36, 40, 44, 52, 64, 68, 72, 76]
    for r in (0, 1, 4, 5, 6, 7):
        op = ARITH[r]
        for k in pick[::2] + [64, 76]:
            out.append((f'f{op} m32 const {k}', fld('m64', MEMA) +
                        m([0xD8], r, MEMK + k) + fstp64(OUTA) + RET))
        for k in (80, 88, 96, 120, 136, 144, 176, 184, 192):
            out.append((f'f{op} m64 const {k}', fld('m64', MEMA) +
                        m([0xDC], r, MEMK + k) + fstp64(OUTA) + RET))
        for k in (200, 204, 212, 216, 220):
            out.append((f'fi{op} m32 const {k}', fld('m64', MEMA) +
                        m([0xDA], r, MEMK + k) + fstp64(OUTA) + RET))
            out.append((f'fi{op} m16 const {k}', fld('m64', MEMA) +
                        m([0xDE], r, MEMK + k + 2) + fstp64(OUTA) + RET))
    for k in K_F32:
        out.append((f'fld m32 const {k}', m([0xD9], 0, MEMK + k) +
                    m([0xDC], 1, MEMA) + fstp64(OUTA) +
                    m([0xD9], 0, MEMK + k) + fstp64(OUTA + 8) + RET))
    for k in K_F64:
        out.append((f'fld m64 const {k}', m([0xDD], 0, MEMK + k) +
                    m([0xDC], 0, MEMA) + fstp64(OUTA) + RET))
    for k in K_I32:
        out.append((f'fild m32 const {k}', m([0xDB], 0, MEMK + k) +
                    fstp64(OUTA) + RET))
        out.append((f'fild m16 const {k}', m([0xDF], 0, MEMK + k) +
                    fstp64(OUTA) + RET))
    # two constants together, and a compare on one
    out.append(('const times const', m([0xD9], 0, MEMK + 20) +
                m([0xD8], 1, MEMK + 24) + m([0xD8], 0, MEMA + 16) +
                m([0xD9], 3, OUTA) + RET))
    out.append(('fcomp const', fld('m64', MEMA) + m([0xD8], 3, MEMK + 20) +
                b'\xdf\xe0' + b'\xa3' + le32(OUTA) + RET))
    return out


def after_call(text, tag):
    parts = text.split(tag)
    return parts[1][:200] if len(parts) > 1 else ''


def check_ftol(name, cut, mid, idx):
    """The cut's own text checks, where its x87 cache is in use."""
    if x86c.FTOL_INLINE or x86c.X87_SLOTS:
        return
    tag = f'c{idx}_{MID if mid else FTOL:08x}(g);'
    if mid is None and '(void)X87_POP();' not in after_call(cut, tag):
        raise SystemExit(f'rcut_test.py: {name}: the cut call of _ftol reads '
                         'back the whole stack')
    if mid is not None and \
            'X87_LOAD;' in after_call(cut, tag).split('\n')[0]:
        raise SystemExit(f'rcut_test.py: {name}: the caller of a function '
                         'that calls _ftol reads back the whole stack')


def write(out, cases, text):
    os.makedirs(out, exist_ok=True)
    head = '/* generated by tests/rcut_test.py: do not edit */\n'
    chunk = 40
    for n in range(0, len(text), chunk):
        name = os.path.join(out, f'rcut_case_{n // chunk:02d}.c')
        with open(name, 'w', encoding='utf-8') as f:
            f.write(head + '#include "guest.h"\n')
            f.write('extern GuestFn rt_wrap_ftol;\n\n')
            if not n:
                f.write(STUBS)
            f.write(''.join(text[n:n + chunk]))
    with open(os.path.join(out, 'rcut_cases.h'), 'w', encoding='utf-8') as f:
        f.write(head)
        for i in range(len(cases)):
            f.write(f'void p{i}_{BASE:08x}(Guest *g);\n'
                    f'void c{i}_{BASE:08x}(Guest *g);\n')
        f.write('static const struct rcut_case cases[] = {\n')
        for i, (name, ftol, kind, depth) in enumerate(cases):
            f.write('\t{ "%s", p%d_%08x, c%d_%08x, %d, %d, %d },\n' % (
                name, i, BASE, i, BASE, ftol, kind, depth))
        f.write(f'}};\n#define NCASES {len(cases)}\n#define MEMA 0x{MEMA:x}u\n'
                f'#define MEMC 0x{MEMC:x}u\n#define OUTA 0x{OUTA:x}u\n'
                f'#define MEMK 0x{MEMK:x}u\n'
                f'#define STRICT {int(not UPSTREAM)}\n')
        f.write(f'static const unsigned char kblob[{len(KBLOB)}] = {{\n')
        for k in range(0, len(KBLOB), 12):
            row = ', '.join(f'0x{b:02x}' for b in KBLOB[k:k + 12])
            f.write(f'\t{row},\n')
        f.write('};\n')


def main():
    out = sys.argv[1]
    cases, text = [], []
    stats = collections.Counter()
    for name, code, kind in frcw_cases():
        i = len(cases)
        plain, _ = translate(f'p{i}_', False, code)
        cut, _ = translate(f'c{i}_', True, code)
        if 'fr_cw(' in cut or 'fr_keep(' not in cut:
            raise SystemExit(f'rcut_test.py: {name}: the cut text still tests '
                             'the precision control')
        if kind and 'RT_FCW_GUARD(' not in cut:
            raise SystemExit(f'rcut_test.py: {name}: no guard after the '
                             'control word\'s load')
        stats['frcw'] += 1
        cases.append((name, 0, kind, 0))
        text.append(f'/* {name} */\n{plain}\n{cut}\n')
    for name, code in rdata_cases():
        i = len(cases)
        plain, _ = translate(f'p{i}_', False, code)
        cut, ctx = translate(f'c{i}_', True, code)
        if 'fcomp' not in name and not ctx.rdata_folds:
            raise SystemExit(f'rcut_test.py: {name}: no constant taken as a '
                             'literal')
        stats['rdata'] += 1
        cases.append((name, 0, 0, 0))
        text.append(f'/* {name} */\n{plain}\n{cut}\n')
    for name, code, mid, depth in ftol_cases():
        i = len(cases)
        plain, _ = translate(f'p{i}_', False, code, mid)
        cut, _ = translate(f'c{i}_', True, code, mid)
        check_ftol(name, cut, mid, i)
        stats['ftol'] += 1
        cases.append((name, 1, 0, depth))
        text.append(f'/* {name} */\n{plain}\n{cut}\n')
    write(out, cases, text)
    frcw, rdata, ftol = stats['frcw'], stats['rdata'], stats['ftol']
    print(f'rcut_test.py: {len(cases)} cases ({frcw} precision control, '
          f'{rdata} read-only constants, {ftol} _ftol calls)')


if __name__ == '__main__':
    main()
