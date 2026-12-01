"""Writes the C of the x87 compare fusion test (tests/x87cmp_test.c).

Each case is a small function: a compare (fcom, fcomp, fcompp, fucom,
fucomp, fucompp, ftst, ficom, ficomp on a float, double or integer in
memory, or on the stack), fnstsw ax, the chain's flag arithmetic (test,
and, cmp, xor, or, sub of ah, al or ax; and eax; sahf), a jump on each
condition, and two paths that return. The recompiler's FunctionTranslator
translates it twice, with the Wii cuts: without the fusion ("plain") and
with it ("fused", wii_cuts.py x87cmp_fuse). The C part runs both on the
same operands, registers and x87 tops, and compares the results.

The continuation decides whether a chain may fuse:
  dead   both paths set eax: ax is dead, the jump becomes one compare.
  ax     both paths return the eax the chain left.
  axlow  one path writes al only: the rest of eax is still read.
  flags  a path reads a flag the chain wrote: not fused.
  cc     a path reads C0-C3 with a second fnstsw: not fused.
  cc2    both paths end in a second compare whose fnstsw is read: the
         first compare's C0-C3 are dead, so it fuses.
This script checks those decisions. Translation switches come from the
environment: XI_TRANSLATE_WII=1 unless set. XI_CUTS_PLAIN=upstream makes
"plain" the translation without any Wii cut.

usage: x87cmp_test.py OUTDIR   (writes x87cmp_cases.h, x87cmp_case_NN.c)
"""
import collections
import os
import struct
import sys

os.environ.setdefault('XI_TRANSLATE_WII', '1')
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(HERE), 'recomp'))

# pylint: disable=wrong-import-position
import capstone  # noqa: E402

import x86c  # noqa: E402

BASE = 0x10000000
MEMA = 0x2000   # the operand in guest memory
FLAGA = 0x3000  # which path ran

# What the translations need of the runtime, written into the first case
# file. (tests/x87cmp_test.c defines the rest.)
STUBS = '''volatile uint32_t rt_lock_contended;
unsigned char *rt_guest_base;
uint32_t rt_reloc_delta;
void rt_safepoint(void) {}

'''

CC = ['o', 'no', 'b', 'ae', 'e', 'ne', 'be', 'a', 's', 'ns', 'p', 'np', 'l',
      'ge', 'le', 'g']


def le32(v):
    return struct.pack('<I', v & 0xFFFFFFFF)


def le16(v):
    return struct.pack('<H', v & 0xFFFF)


# (name, operand kind for tests/x87cmp_test.c, bytes)
COMPARES = [
    ('fcom m32', 0, b'\xd8\x15' + le32(MEMA)),
    ('fcomp m32', 0, b'\xd8\x1d' + le32(MEMA)),
    ('fcom m64', 1, b'\xdc\x15' + le32(MEMA)),
    ('fcomp m64', 1, b'\xdc\x1d' + le32(MEMA)),
    ('ficom m32', 2, b'\xda\x15' + le32(MEMA)),
    ('ficomp m32', 2, b'\xda\x1d' + le32(MEMA)),
    ('ficom m16', 3, b'\xde\x15' + le32(MEMA)),
    ('ficomp m16', 3, b'\xde\x1d' + le32(MEMA)),
    ('fcom st1', 4, b'\xd8\xd1'), ('fcomp st1', 4, b'\xd8\xd9'),
    ('fcom st2', 4, b'\xd8\xd2'), ('fucom st1', 4, b'\xdd\xe1'),
    ('fucomp st1', 4, b'\xdd\xe9'), ('fcompp', 4, b'\xde\xd9'),
    ('fucompp', 4, b'\xda\xe9'), ('ftst', 5, b'\xd9\xe4'),
]
FNSTSW = b'\xdf\xe0'


def chains():
    """(name, bytes) of every flag-setting sequence: the game's, and the
    ones next to them."""
    out = []
    for imm in (0x01, 0x04, 0x05, 0x40, 0x41, 0x44, 0x45, 0x02, 0x08, 0x10,
                0x20, 0x80, 0x00, 0xFF, 0x0C, 0x28):
        out.append((f'test ah,{imm:#x}', b'\xf6\xc4' + bytes([imm])))
    for imm in (0x45, 0x41, 0x44, 0x01, 0x05):
        out.append((f'and ah,{imm:#x}', b'\x80\xe4' + bytes([imm])))
    for a, c in ((0x45, 0x01), (0x45, 0x40), (0x45, 0x00), (0x45, 0x45),
                 (0x41, 0x01), (0x44, 0x40), (0x05, 0x01)):
        out.append((f'and ah,{a:#x}; cmp ah,{c:#x}',
                    b'\x80\xe4' + bytes([a]) + b'\x80\xfc' + bytes([c])))
    for imm in (0x40, 0x01, 0x45, 0x00):
        out.append((f'cmp ah,{imm:#x}', b'\x80\xfc' + bytes([imm])))
    out.append(('and ah,0x45; xor ah,0x40', b'\x80\xe4\x45\x80\xf4\x40'))
    out.append(('and ah,0x45; sub ah,1', b'\x80\xe4\x45\x80\xec\x01'))
    out.append(('or ah,1', b'\x80\xcc\x01'))
    out.append(('sahf', b'\x9e'))
    out.append(('test al,1', b'\xa8\x01'))
    out.append(('test ax,0x4100', b'\x66\xa9' + le16(0x4100)))
    out.append(('test ax,0x0500', b'\x66\xa9' + le16(0x0500)))
    out.append(('and ax,0x4500', b'\x66\x25' + le16(0x4500)))
    for imm in (0x4100, 0x100, 0x4500, 0x400, 0x4000, 0x500, 0x4400):
        out.append((f'and eax,{imm:#x}', b'\x25' + le32(imm)))
        out.append((f'test eax,{imm:#x}', b'\xa9' + le32(imm)))
    return out


def jcc(cc, rel):
    return bytes([0x70 + cc, rel])


def mov_flag(v):
    """mov byte [FLAGA], v"""
    return b'\xc6\x05' + le32(FLAGA) + bytes([v])


def continuations(second):
    """name -> (fall-through path, taken path, expect fused)"""
    ret = b'\xc3'
    set1 = mov_flag(1)
    set2 = mov_flag(2)
    return {
        'dead': (set2 + b'\xb8' + le32(0x22222222) + ret,
                 set1 + b'\xb8' + le32(0x11111111) + ret, True),
        'ax': (set2 + ret, set1 + ret, True),
        'axlow': (set2 + b'\xb0\x05' + ret, set1 + ret, True),
        'flags': (set2 + b'\x0f\x94\xc1' + ret, set1 + ret, False),
        'cc': (set2 + b'\xb8' + le32(0x22222222) + ret,
               set1 + FNSTSW + ret, False),
        'cc2': (set2 + second + FNSTSW + ret, set1 + second + FNSTSW + ret,
                True),
    }


class Stub:
    """What FunctionTranslator needs of recomp.py's Program, for one small
    code image, with the Wii cuts on (wii_prepass.setup)."""

    def __init__(self, prefix, fuse, code, cc_r=(), cc_k=(), entries=(),
                 wii=True):
        self.md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
        self.md.detail = True
        self.prefix = prefix
        self.code = code
        self.base = BASE
        self.image = bytes(code)
        self.entries = {BASE} | set(entries)
        self.functions = {e: [(e, e + 1)] for e in entries}
        self.functions[BASE] = [(BASE, BASE + len(code))]
        self.hooks, self.hooked, self.referenced = {}, set(), set()
        self.relocs, self.switches, self.wraps, self.patches = set(), {}, {}, {}
        self.setjmp, self.setjmp_sites = set(), []
        self.wii = self.wii_sync = wii
        self.flags_nf = True
        self.flags_calls = x86c.FLAGS_CALLS
        self.flags_entry_live, self.flags_keep_ret = set(), set()
        self.x87_mode, self.regs_mode = 'trim', 'trim'
        self.x87_summaries, self.x87_abi, self.x87_unknown_callees = (
            {}, set(), set())
        self.x87cmp = fuse
        self.cc_reads, self.cc_keeps = set(cc_r), set(cc_k)
        self.x87cmp_stats = collections.Counter()
        self.frcw = False
        self.rdata_ranges, self.rdata_relocs, self.rdata_folds = [], set(), {}
        self.ftol_entry = self.ftol_regs = None
        self.wii_opaque = set()

    def read(self, a, n):
        o = a - BASE
        return bytes(self.code[o:o + n]).ljust(n, b'\xcc')


def translate(prefix, fuse, code, **kw):
    ctx = Stub(prefix, fuse, code, **kw)
    t = x86c.FunctionTranslator(ctx, BASE, [(BASE, BASE + len(code))])
    return '\n'.join(t.translate()), ctx


def selection():
    """(compare, chain, condition, continuation) of every case: the game's
    chains on every compare; every chain and condition on two compares; and
    the continuations that must not fuse."""
    cmps = {c[0]: c for c in COMPARES}
    chs = dict(chains())
    game = ['test ah,0x1', 'test ah,0x4', 'test ah,0x5', 'test ah,0x40',
            'test ah,0x41', 'test ah,0x44', 'test ah,0x45',
            'and ah,0x45; cmp ah,0x40', 'sahf', 'and eax,0x4100',
            'and eax,0x100']
    sel = []
    for c in COMPARES:
        for ch in game:
            for cc in (4, 5, 10, 11, 2, 3, 6, 7):
                for k in ('dead', 'ax'):
                    sel.append((c[0], ch, cc, k))
    for c in ('fcomp m32', 'ftst'):
        for ch in chs:
            for cc in range(16):
                for k in ('dead', 'ax', 'axlow'):
                    sel.append((c, ch, cc, k))
    for c in COMPARES:
        for ch in ('test ah,0x5', 'test ah,0x41', 'and eax,0x4100', 'sahf'):
            for cc in (4, 5, 10, 11):
                for k in ('flags', 'cc', 'cc2'):
                    sel.append((c[0], ch, cc, k))
    return cmps, chs, list(dict.fromkeys(sel))


def text_of(prefix, fuse, code, **kw):
    return translate(prefix, fuse, code, **kw)[0].replace(prefix, '')


def prepass_guards():
    """A function whose callers read the C0-C3 it returns with (cc_keeps), and a
    call into a function that reads them at entry (cc_reads), keep C0-C3: not
    fused, though ax and the flags are dead. The same code with the sets
    empty fuses. Returns the number of failures."""
    bad = 0
    callee = BASE + 0x100
    fall, taken, _ = continuations(b'')['dead']
    # fcomp m32; fnstsw ax; test ah,5; jne
    head = b'\xd8\x1d' + le32(MEMA) + FNSTSW + b'\xf6\xc4\x05'
    code = head + jcc(5, len(fall)) + fall + taken
    plain = text_of('plain_', False, code)
    if text_of('fused_', True, code) == plain:
        print('FAIL no fusion in the guard case with the sets empty')
        bad += 1
    if text_of('fused_', True, code, cc_k={BASE}) != plain:
        print('FAIL a return in cc_keeps fused: its callers read C0-C3')
        bad += 1
    # a call into a reader of C0-C3 on the fall-through path
    fall2 = b'\xe8\x00\x00\x00\x00' + fall
    code2 = head + jcc(5, len(fall2)) + fall2 + taken
    off = code2.index(b'\xe8\x00\x00\x00\x00')
    rel = struct.pack('<i', callee - (BASE + off + 5))
    code2 = code2[:off] + b'\xe8' + rel + code2[off + 5:]
    kw = {'entries': (callee,)}
    plain2 = text_of('plain_', False, code2, **kw)
    if text_of('fused_', True, code2, **kw) == plain2:
        print('FAIL no fusion before a call that does not read C0-C3')
        bad += 1
    if text_of('fused_', True, code2, cc_r={callee}, **kw) != plain2:
        print('FAIL fused before a call into a reader of C0-C3')
        bad += 1
    return bad


def write(out, cases, text):
    os.makedirs(out, exist_ok=True)
    chunk = 500
    head = '/* generated by tests/x87cmp_test.py: do not edit */\n'
    for n in range(0, len(text), chunk):
        name = os.path.join(out, f'x87cmp_case_{n // chunk:02d}.c')
        with open(name, 'w', encoding='utf-8') as f:
            f.write(head + '#include "guest.h"\n\n')
            if not n:
                f.write(STUBS)
            f.write(''.join(text[n:n + chunk]))
    with open(os.path.join(out, 'x87cmp_cases.h'), 'w',
              encoding='utf-8') as f:
        f.write(head)
        for i in range(len(cases)):
            f.write(f'void plain_{i}(Guest *g);\nvoid fused_{i}(Guest *g);\n')
        f.write('static const struct x87cmp_case cases[] = {\n')
        for i, (name, kind, is_fused) in enumerate(cases):
            f.write('\t{ "%s", plain_%d, fused_%d, %d, %d },\n' % (
                name, i, i, kind, int(is_fused)))
        f.write('};\n#define NCASES %d\n#define STRICT %d\n' % (
            len(cases), os.environ.get('XI_CUTS_PLAIN') != 'upstream'))


def main():
    out = sys.argv[1]
    cases, text, bad = [], [], prepass_guards()
    n_fused = 0
    cmps, chs, sel = selection()
    for cname, chname, cc, kname in sel:
        _, kind, cbytes = cmps[cname]
        # cc2's second compare: fcom st1
        fall, taken, _ = continuations(b'\xd8\xd1')[kname]
        code = cbytes + FNSTSW + chs[chname] + jcc(cc, len(fall)) + fall + \
            taken
        name = f'{cname} | {chname} | j{CC[cc]} | {kname}'
        try:
            plain, _ = translate('plain_', False, code)
            fused, _ = translate('fused_', True, code)
        except x86c.Unsupported as e:
            raise SystemExit(f'{name}: {e}') from e
        is_fused = plain.replace('plain_', '') != fused.replace('fused_', '')
        if os.environ.get('XI_CUTS_PLAIN') == 'upstream':
            plain, _ = translate('plain_', False, code, wii=False)
        if kname in ('flags', 'cc') and is_fused:
            print(f'FAIL {name}: fused, though the continuation reads what '
                  'the chain leaves')
            bad += 1
        n_fused += is_fused
        idx = len(cases)
        cases.append((name, kind, is_fused))
        plain = plain.replace(f'void plain_{BASE:08x}', f'void plain_{idx}')
        fused = fused.replace(f'void fused_{BASE:08x}', f'void fused_{idx}')
        text.append(f'/* {name} */\n{plain}\n\n{fused}\n')
    write(out, cases, text)
    print(f'x87cmp_test.py: {len(cases)} cases, {n_fused} fused, '
          f'{len(cases) - n_fused} left as they were')
    if bad:
        raise SystemExit(1)


if __name__ == '__main__':
    main()
