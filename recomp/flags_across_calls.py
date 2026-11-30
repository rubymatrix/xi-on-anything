"""Finds which flags cross a call, in either direction.

A call or return can then leave the arithmetic flags (CF PF AF ZF SF OF)
out of what it stores and loads (runtime/guest.h REGS_STORE_CALL) when
nothing on the other side reads them.

  * Entry readers read a flag on some path from entry before writing it.
    Example: MSVC's _RTC_CheckEsp does `jne fail; ret` on the ZF of the
    caller's `cmp esi, esp`. A call to one stores all flags.
  * Return readers are functions whose caller reads a flag after the call
    returns, before writing it. They store all flags at their returns.

A scan follows straight-line code and unconditional direct jumps from an
address. It ends as:
  * clean: every tracked flag is written before any is read.
  * reads: a flag is read first, or the scan cannot see past something (an
    indirect jump, a conditional branch before all flags are written, or
    its budget).
  * a return with flags still live: they go back to the caller as they
    came. From an entry, that is no read. After a call site, it is a read
    if the function is a return reader.
  * a call with flags still live: a read if the callee is an entry reader
    or the call is indirect.

Both sets are fixpoints over these scans. recomp.py uses them when
translating (Program.flag_entry, Program.flag_return). Run alone, it
prints the counts:

  python recomp/flags_across_calls.py <meta.json> <image.dll>
"""
from capstone import x86_const as X

FLAGS = {
    'cf': (X.X86_EFLAGS_TEST_CF, X.X86_EFLAGS_MODIFY_CF | X.X86_EFLAGS_RESET_CF | X.X86_EFLAGS_SET_CF |
           X.X86_EFLAGS_UNDEFINED_CF),
    'pf': (X.X86_EFLAGS_TEST_PF, X.X86_EFLAGS_MODIFY_PF | X.X86_EFLAGS_RESET_PF | X.X86_EFLAGS_SET_PF |
           X.X86_EFLAGS_UNDEFINED_PF),
    'zf': (X.X86_EFLAGS_TEST_ZF, X.X86_EFLAGS_MODIFY_ZF | X.X86_EFLAGS_RESET_ZF | X.X86_EFLAGS_SET_ZF |
           X.X86_EFLAGS_UNDEFINED_ZF),
    'sf': (X.X86_EFLAGS_TEST_SF, X.X86_EFLAGS_MODIFY_SF | X.X86_EFLAGS_RESET_SF | X.X86_EFLAGS_SET_SF |
           X.X86_EFLAGS_UNDEFINED_SF),
    'of': (X.X86_EFLAGS_TEST_OF, X.X86_EFLAGS_MODIFY_OF | X.X86_EFLAGS_RESET_OF | X.X86_EFLAGS_SET_OF |
           X.X86_EFLAGS_UNDEFINED_OF),
}
# Reads go by mnemonic, not capstone's flag bits. Capstone reports none for
# some forms (test r/m8, r8), and a missed read would drop flags that code
# needs. A conditional reads its condition's flags (CC_READS). AF is read
# only by the BCD adjustments and pushf/lahf (READS_ALL). test, and, or and
# the shifts leave it undefined, so it is not tracked.
CC_READS = {
    'o': 'of', 'no': 'of', 'b': 'cf', 'c': 'cf', 'nae': 'cf', 'ae': 'cf', 'nb': 'cf', 'nc': 'cf', 'e': 'zf', 'z': 'zf',
    'ne': 'zf', 'nz': 'zf', 'be': 'cf zf', 'na': 'cf zf', 'a': 'cf zf', 'nbe': 'cf zf', 's': 'sf', 'ns': 'sf',
    'p': 'pf', 'pe': 'pf', 'np': 'pf', 'po': 'pf', 'l': 'sf of', 'nge': 'sf of', 'ge': 'sf of', 'nl': 'sf of',
    'le': 'zf sf of', 'ng': 'zf sf of', 'g': 'zf sf of', 'nle': 'zf sf of',
}
READS_ALL = {'pushf', 'pushfd', 'lahf', 'into', 'daa', 'das', 'aaa', 'aas', 'salc'}
READS_CF = {'adc', 'sbb', 'rcl', 'rcr', 'cmc', 'fcmovb', 'fcmovnb', 'fcmovbe', 'fcmovnbe', 'fcmove', 'fcmovne',
            'fcmovu', 'fcmovnu'}
# Writers by mnemonic: all five flags, or all but CF. Capstone's bits cover
# the rest.
WRITE_ALL = {'cmp', 'test', 'add', 'sub', 'and', 'or', 'xor', 'neg', 'adc', 'sbb', 'cmpxchg', 'xadd', 'sahf',
             'popf', 'popfd', 'bsf', 'bsr', 'comiss', 'comisd', 'ucomiss', 'ucomisd', 'fcomi', 'fcomip', 'fucomi',
             'fucomip', 'cmpsb', 'cmpsw', 'cmpsd', 'scasb', 'scasw', 'scasd'}
WRITE_NO_CF = {'inc', 'dec'}
CLEAN, READS, RET = 'clean', 'reads', 'ret'


def reads_of(ins):
    """Returns the tracked flags ins reads (all of them for READS_ALL)."""
    mn = ins.mnemonic
    if mn in READS_ALL:
        return set(FLAGS)
    if mn in READS_CF:
        return {'cf', 'zf', 'pf'} if mn.startswith('fcmov') else {'cf'}
    for pre in ('set', 'cmov'):
        if mn.startswith(pre) and mn[len(pre):] in CC_READS:
            return set(CC_READS[mn[len(pre):]].split())
    if mn.startswith('j') and mn[1:] in CC_READS:
        return set(CC_READS[mn[1:]].split())
    if mn in ('loope', 'loopz', 'loopne', 'loopnz'):
        return {'zf'}
    if mn.startswith('rep') and ('cmps' in ins.op_str or 'scas' in ins.op_str or mn.startswith(('repe', 'repne'))):
        return set()  # repe/repne: its own compares' ZF
    return set()


def writes_of(ins):
    mn = ins.mnemonic.split()[-1] if ins.mnemonic.startswith('rep') else ins.mnemonic
    if mn in WRITE_ALL:
        return set(FLAGS)
    if mn in WRITE_NO_CF:
        return set(FLAGS) - {'cf'}
    if mn in ('shl', 'sal', 'shr', 'sar', 'rol', 'ror', 'rcl', 'rcr', 'shld', 'shrd'):
        if ins.op_str.endswith('cl'):
            return set()  # a count of 0 changes nothing
    try:
        ef = ins.eflags
    except Exception:
        return set()
    return set(f for f, (_, w) in FLAGS.items() if ef & w)


def scan(prog, va, budget=64):
    """Returns what code from va does with the flags it finds.

    Both sides of a conditional branch are followed.

    Returns:
        CLEAN, READS, or, when every path leaves with some flags unwritten,
        the set of ways out: RET or ('call', target). target is None for
        an indirect call.
    """
    ends = set()
    work = [(va, frozenset(FLAGS))]
    seen = set()
    steps = 0
    while work:
        pc, live = work.pop()
        while True:
            steps += 1
            if steps > budget or (pc, live) in seen:
                return READS
            seen.add((pc, live))
            try:
                found = list(prog.md.disasm(prog.read(pc, 16), pc, count=1))
            except Exception:
                return READS
            if not found:
                return READS
            ins = found[0]
            mn = ins.mnemonic
            if reads_of(ins) & live:
                return READS
            live = live - writes_of(ins)
            if not live:
                break  # this path is clean
            op = ins.operands[0] if ins.operands else None
            direct = op is not None and op.type == X.X86_OP_IMM
            nxt = ins.address + ins.size
            if mn == 'jmp':
                if not direct:
                    return READS
                pc = op.imm & 0xFFFFFFFF
                continue
            if mn.startswith('j') or mn.startswith('loop') or mn == 'jecxz':
                if not direct:
                    return READS
                work.append((op.imm & 0xFFFFFFFF, live))
                pc = nxt
                continue
            if mn == 'call':
                ends.add(('call', op.imm & 0xFFFFFFFF if direct else None))
                break
            if mn in ('ret', 'retn'):
                ends.add(RET)
                break
            if mn in ('int3', 'hlt', 'ud2'):
                break  # never returns here
            pc = nxt
    return frozenset(ends) if ends else CLEAN


def entry_readers(prog):
    """Returns the functions that read a flag at entry.

    A fixpoint: a function is a reader if its scan reads, or reaches an
    indirect call or a call to a reader with flags unwritten.
    """
    entry_scan = {e: scan(prog, e) for e in prog.entries}
    entry = set()
    changed = True
    while changed:
        changed = False
        for e, v in entry_scan.items():
            if e not in entry and (v == READS or (v != CLEAN and any(
                    x != RET and (x[1] is None or x[1] in entry) for x in v))):
                entry.add(e)
                changed = True
    return entry


def analyze(prog):
    """Returns (entry readers, return readers).

    Return readers is None when every return must store the flags. That
    happens when a caller reads them after an indirect call, whose callee
    is unknown.
    """
    entry_scan = {e: scan(prog, e) for e in prog.entries}
    sites = []  # (function, call target or None, scan after the call)
    tails = {}
    for e, ranges in prog.functions.items():
        for lo, hi in ranges:
            for ins in prog.md.disasm(prog.read(lo, hi - lo), lo):
                op = ins.operands[0] if ins.operands else None
                direct = op is not None and op.type == X.X86_OP_IMM
                if ins.mnemonic == 'call':
                    after = scan(prog, ins.address + ins.size)
                    if after != CLEAN:
                        sites.append((e, op.imm & 0xFFFFFFFF if direct else None, after))
                elif ins.mnemonic == 'jmp' and direct:
                    t = op.imm & 0xFFFFFFFF
                    if t in prog.entries and t != e:
                        tails.setdefault(e, set()).add(t)

    entry = set()
    changed = True
    while changed:
        changed = False
        for e, v in entry_scan.items():
            if e in entry:
                continue
            if v == READS or (v != CLEAN and any(x != RET and (x[1] is None or x[1] in entry) for x in v)):
                entry.add(e)
                changed = True

    ret = set()
    indirect = False
    changed = True
    while changed:
        changed = False
        for e, callee, after in sites:
            reads = after == READS or (after != CLEAN and any(
                (x == RET and e in ret) or (x != RET and (x[1] is None or x[1] in entry)) for x in after))
            if not reads:
                continue
            if callee is None:
                indirect = True
            elif callee not in ret:
                ret.add(callee)
                changed = True
        # A return reader's tail jumps return for it.
        for e in list(ret):
            for t in tails.get(e, ()):
                if t not in ret:
                    ret.add(t)
                    changed = True
    return entry, (None if indirect else ret)


if __name__ == '__main__':
    import json
    import os
    import sys
    sys.path.insert(0, os.path.dirname(__file__))
    import recomp
    prog = recomp.Program(json.load(open(sys.argv[1])), sys.argv[2])
    ent, ret = analyze(prog)
    print('%d functions; %d read a flag at entry; %s store them at their returns' % (
        len(prog.entries), len(ent), 'all (a caller reads them after an indirect call)' if ret is None else len(ret)))
    print('entry readers:', ' '.join('%x' % e for e in sorted(ent)[:30]))
    if ret:
        print('return readers:', ' '.join('%x' % e for e in sorted(ret)[:30]))
