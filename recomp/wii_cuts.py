"""The Wii's translation cuts, per function: a smaller C translation.

The Wii has 24 MB of fast memory for code, so its translation trades the
desktop's simple forms for analyses that drop moves nobody needs. All of
it is off unless XI_TRANSLATE_WII=1, and each cut has its own switch:

  XI_RECOMP_FLAGS   flags at calls and returns only where read
  XI_RECOMP_REGS    registers at calls and returns only where needed
  XI_RECOMP_X87     the x87 locals as a cache of g's stack
  XI_RECOMP_X87CMP  an x87 compare chain as one C compare
  XI_RECOMP_FRCW    no precision-control test on x87 results
  XI_RECOMP_RDATA   x87 operands in read-only data as literals
  XI_RECOMP_FTOL    a call of _ftol moves only what _ftol touches

x86c.FunctionTranslator inherits WiiCuts. recomp.py runs the whole-program
pre-passes (wii_prepass.py) and stores what they find on its Program, which
these methods read as self.ctx. With XI_RECOMP_FLAGS or XI_RECOMP_REGS on,
x86c.py emits plain REGS_STORE and REGS_LOAD at every sync point (a call, a
return, a jump out, a hook, a fatal error), and wii_translate() places the
final forms (runtime/guest.h, under XI_WII_TRANSLATION).

Upstream's XI_TRANSLATE_FAST passes stay on in Wii mode:
  * x87_slots.py keeps the stack in fixed locals where it can. The cache
    here takes the functions it declines.
  * regs_across_calls.py says what a callee reads and changes. The
    register masks here use it at each direct call and return.
  * flags_across_calls.py decides flags per call in the few functions
    whose flags do cross a call.
"""
import collections
import os
import re

from capstone import x86_const as X

import flags_across_calls


def wii(name, default=None):
    """A Wii cut's switch: its own variable, else XI_TRANSLATE_WII."""
    v = os.environ.get(name)
    if v is None:
        v = default if default is not None else os.environ.get(
            'XI_TRANSLATE_WII', '0')
    return v in ('1', 'trim')


FLAGS = wii('XI_RECOMP_FLAGS')
REGS = wii('XI_RECOMP_REGS')
X87 = wii('XI_RECOMP_X87')
X87CMP = wii('XI_RECOMP_X87CMP')
FRCW = wii('XI_RECOMP_FRCW')
# Literal operands need FRCW: with fr_cw's test still there, GCC fuses a
# product with a literal into the next sum on one path.
RDATA = wii('XI_RECOMP_RDATA', '1' if FRCW else '0')
FTOL = wii('XI_RECOMP_FTOL')
ON = FLAGS or REGS or X87 or X87CMP or FRCW or RDATA or FTOL

# Emitted x87 statements that use the whole x87 state in g (x86c.py).
X87_WHOLE = ('fenv_load(', 'fenv_store(', 'fsave(', 'frstor(', 'fxam(',
             'g->top')

FLAG_NAMES = ('cf', 'pf', 'af', 'zf', 'sf', 'of')
FLAG_BIT = {n: 1 << k for k, n in enumerate(FLAG_NAMES)}
ALL_FLAGS = (1 << 6) - 1
REG_NAMES = ('eax', 'ecx', 'edx', 'ebx', 'esp', 'ebp', 'esi', 'edi', 'df')
REG_BIT = {r: 1 << k for k, r in enumerate(REG_NAMES)}
REGS_ALL = (1 << 9) - 1
DF = REG_BIT['df']

_WRITE_RE = re.compile(r'(?<![\w>.])(cf|pf|af|zf|sf|of)\s*=(?!=)')
_READ_RE = re.compile(r'(?<![\w>.])(cf|pf|af|zf|sf|of)\b(?!\s*=[^=])')
_COND_RE = re.compile(r'\b(if|switch|while|for)\b')
# Sync points: x86c.py's plain forms, and upstream's FAST forms.
_SYNC_RE = re.compile(r'\bREGS_(STORE|LOAD)(?:_NF|_CALL)?;'
                      r'|\bREGS_(PUT|GET)\(0x[0-9A-F]+u\);'
                      r'|\bRT_(?:UNIMPL|BADJUMP|DIVIDE|TRAP)\(')
_STORE_RE = re.compile(r'\bREGS_STORE(?:_NF|_CALL)?;'
                       r'|\bREGS_PUT\(0x[0-9A-F]+u\);')
_LOAD_RE = re.compile(r'\bREGS_LOAD(?:_NF|_CALL)?;'
                      r'|\bREGS_GET\(0x[0-9A-F]+u\);')
_PLAIN_RE = re.compile(r'\bREGS_(STORE|LOAD);'
                       r'|\bRT_(UNIMPL|BADJUMP|DIVIDE|TRAP)\(')
_GOTO_RE = re.compile(r'\bgoto L_([0-9a-f]{8});')
_X87_TOK = re.compile(r'fpush\(|fpop\(|\bST\(([0-7])\)')
_X87_STATE = ('fenv_load(', 'fsave(', 'frstor(', 'g->top', 'RT_SETJMP',
              'RT_UNIMPL')
_X87_DIRTY_TOK = re.compile(r'fpush\(|fpop\(|\bST\(([0-7])\)\s*=(?!=)')
_R = r'(eax|ecx|edx|ebx|esp|ebp|esi|edi|df)'
_R_REF = re.compile(r'(?<![\w>.])' + _R + r'\b')
_R_ASSIGN = re.compile(r'(?<![\w>.])' + _R + r'\s*=(?!=)')
_R_UPDATE = re.compile(r'(?<![\w>.])' + _R +
                       r'\s*(?:(?:[-+*/%&|^]|<<|>>)=|\+\+|--)'
                       r'|(?:\+\+|--)\s*' + _R + r'\b')

# The compare fusion: ah after fnstsw for each outcome. C3 is bit 6, C2
# bit 2, C0 bit 0.
_CC_BITS = {'gt': 0x00, 'lt': 0x01, 'eq': 0x40, 'un': 0x45}
_CMP_RE = re.compile(r'(?:uint32_t A = [^;]*; )?fcom\(g, ST\(0\), ([^;]*)\);'
                     r'((?: fpop\(g\);)*)')
_FNSTSW = 'eax = (eax & 0xFFFF0000u) | fstsw(g);'
_CHAIN_OPS = ('test', 'and', 'or', 'xor', 'cmp', 'sub', 'add')
_AX_NAMES = ('eax', 'ax', 'ah', 'al')
_JCC_NEEDS = {
    'o': 'of', 'no': 'of', 'b': 'cf', 'ae': 'cf', 'e': 'zf', 'ne': 'zf',
    's': 'sf', 'ns': 'sf', 'p': 'pf', 'np': 'pf', 'be': 'cf zf', 'a': 'cf zf',
    'l': 'sf of', 'ge': 'sf of', 'le': 'zf sf of', 'g': 'zf sf of'}
_COND = {
    frozenset(): None,
    frozenset(('gt',)): 'xa_ > xb_',
    frozenset(('lt',)): 'xa_ < xb_',
    frozenset(('eq',)): 'xa_ == xb_',
    frozenset(('un',)): '(xa_ != xa_ || xb_ != xb_)',
    frozenset(('gt', 'lt')): '(xa_ > xb_ || xa_ < xb_)',
    frozenset(('gt', 'eq')): 'xa_ >= xb_',
    frozenset(('lt', 'eq')): 'xa_ <= xb_',
    frozenset(('gt', 'un')): '!(xa_ <= xb_)',
    frozenset(('lt', 'un')): '!(xa_ >= xb_)',
    frozenset(('eq', 'un')): '!(xa_ > xb_ || xa_ < xb_)',
    frozenset(('lt', 'eq', 'un')): '!(xa_ > xb_)',
    frozenset(('gt', 'eq', 'un')): '!(xa_ < xb_)',
    frozenset(('gt', 'lt', 'un')): 'xa_ != xb_',
    frozenset(('gt', 'lt', 'eq')): '(xa_ <= xb_ || xa_ > xb_)',
    frozenset(('gt', 'lt', 'eq', 'un')): '1',
}
_KONST = {'f32': (4, 'rt_kf32(0x%08Xu)'), 'f64': (8, 'rt_kf64(0x%016Xull)'),
          'i32': (4, '(double)(int32_t)0x%08Xu'),
          'i16': (2, '(double)(int16_t)0x%04Xu')}


class Unplaceable(Exception):
    """A sync point the placement cannot follow: the function keeps the
    full moves."""


def flag_text(bits):
    return ','.join(f for f in FLAG_NAMES if bits & FLAG_BIT[f])


def x87_class(ctx, e):
    """What a call to e does to the x87, for x87_after.

    Returns (need, delta); '?' when e takes no x87 argument and its delta
    is told at run time (X87_RESYNC); None when unknown or it never returns
    (all of it is read back).
    """
    summaries = getattr(ctx, 'x87_summaries', {})
    abi = getattr(ctx, 'x87_abi', set())
    s = summaries.get(e, 'noreturn')
    if e in getattr(ctx, 'x87_unknown_callees', ()):
        # The host may replace it, or a patch change it: the ABI at best.
        if e in abi or (isinstance(s, tuple) and s[0] == 0):
            return '?'
        return None
    if isinstance(s, tuple):
        return s
    return '?' if e in abi else None


def x87_summary(facts, e, summaries, unknown_callees=()):
    """Follows a function's x87 depth from its entry (index e) at depth 0.

    Args:
        facts: WiiCuts.x87_facts of the function.
        summaries: (need, delta) of the callees known so far, or None
            (unknown). An entry absent is not known yet or never returns.

    Returns:
        (need, delta, depths, reason). need is how many of its caller's
        slots it reads, delta how the depth changed when it returns. need
        is None (and reason says why) when the depth cannot be followed.
        delta is None when it never returns. depths has (before, after)
        per instruction, or None where unreachable.
    """
    n = len(facts)
    depth = [None] * n
    after = [None] * n
    if e is None:
        return None, None, None, 'no entry'
    need, rets = 0, set()
    depth[e] = 0
    work = [e]

    def callee(c):
        if c in unknown_callees:
            return 'patched callee'
        if c not in summaries:
            return None
        if summaries[c] is None:
            return 'unknown callee'
        return summaries[c]

    while work:
        k = work.pop()
        d = depth[k]
        succ, off, ineed, call, tails, ret, unknown, _ = facts[k]
        if unknown:
            return None, None, None, 'whole-state instruction'
        need = max(need, ineed - d)
        d1 = d + off
        d2 = d1
        if call == 'indirect':
            return None, None, None, 'indirect call'
        if call is not None and call != 'host':
            s = callee(call)
            if isinstance(s, str):
                return None, None, None, s
            if s is None:
                d2 = None  # nothing after it is reached from here yet
            else:
                need = max(need, s[0] - d1)
                d2 = d1 + s[1]
        for t in tails:
            if t is None:
                return None, None, None, 'indirect call'
            s = callee(t)
            if isinstance(s, str):
                return None, None, None, s
            if s is None:
                continue
            need = max(need, s[0] - d1)
            rets.add(d1 + s[1])
        if ret:
            rets.add(d1)
        after[k] = d2
        if d2 is None:
            continue
        if d2 > 8 or d2 < -8:
            return None, None, None, 'depth out of range'
        for s in succ:
            if depth[s] is None:
                depth[s] = d2
                work.append(s)
            elif depth[s] != d2:
                return None, None, None, 'depth differs at a join'
    if len(rets) > 1:
        return None, None, None, 'returns at different depths'
    delta = next(iter(rets)) if rets else None
    depths = [(depth[k], after[k]) if depth[k] is not None else None
              for k in range(n)]
    return need, delta, depths, None


def x87_flags(op, a, b, bits):
    """(result, {flag: 0|1}) of an 8 or 16-bit test, and, or, xor, cmp,
    sub or add a, b, as x86c.py writes them."""
    m = (1 << bits) - 1
    sign = bits - 1
    if op in ('test', 'and'):
        r = a & b
    elif op == 'or':
        r = a | b
    elif op == 'xor':
        r = a ^ b
    elif op in ('sub', 'cmp'):
        r = (a - b) & m
    else:
        r = (a + b) & m
    f = {'zf': int(r == 0), 'sf': (r >> sign) & 1,
         'pf': int(bin(r & 0xFF).count('1') % 2 == 0)}
    if op in ('test', 'and', 'or', 'xor'):
        f.update(cf=0, of=0, af=0)
    elif op in ('sub', 'cmp'):
        f.update(cf=int(a < b), of=(((a ^ b) & (a ^ r)) >> sign) & 1,
                 af=((a ^ b ^ r) >> 4) & 1)
    else:
        f.update(cf=int(r < a), of=(((a ^ r) & (b ^ r)) >> sign) & 1,
                 af=((a ^ b ^ r) >> 4) & 1)
    return r, f


def _backward(n, succ, use, kill):
    """Backward liveness of bit masks (or bools) to a fixpoint."""
    live = [0] * n
    changed = True
    while changed:
        changed = False
        for k in range(n - 1, -1, -1):
            out = 0
            for s in succ[k]:
                out |= live[s]
            v = use[k] | (out & ~kill[k])
            if v != live[k]:
                live[k], changed = v, True
    return live


class WiiCuts:
    """The cuts as FunctionTranslator methods. Each instruction is an info:
    (ins, C statements, falls through), in address order."""

    # ------------------------------------------------------------ control flow

    def cfg(self, infos):
        """Successor indexes per instruction. Gotos the emitted text adds
        (native loops, a native matrix product) count as edges too."""
        self._cfg_index = {ins.address: k
                           for k, (ins, _, _) in enumerate(infos)}
        succ = []
        for ins, stmts, falls in infos:
            nxt = []
            if falls:
                f = self._cfg_index.get(ins.address + ins.size)
                if f is not None:
                    nxt.append(f)
            targets = list(self.jump_targets(ins))
            for s in stmts:
                targets += [int(t, 16) for t in _GOTO_RE.findall(s)]
            for t in targets:
                f = self._cfg_index.get(t)
                if f is not None and f not in nxt:
                    nxt.append(f)
            succ.append(tuple(nxt))
        return succ

    def falls_out(self, ins, falls):
        """It falls into the next function (translated as a tail call)."""
        return falls and ins.address + ins.size not in self._cfg_index

    def is_call(self, ins, text):
        return ins.mnemonic == 'call' and 'REGS_STORE' in text

    def targets_in(self, text):
        return [int(t, 16) for t in re.findall(
            r'\b%s([0-9a-f]{8})\(g\)' % re.escape(self.ctx.prefix), text)]

    # ------------------------------------------------------------ flags
    #
    # The arithmetic flags are C locals, which the C compiler drops where
    # nothing reads them. Every sync point reads them all: it stores them to
    # g. Compiled x86 code never carries a flag across a call or a return,
    # so there the flags need not go to g at all, and the flag arithmetic
    # nobody else reads goes. That is checked per function by a backward
    # liveness over the C each instruction became. A function that reads a
    # flag at its entry, or after a call before setting it, keeps the flags
    # at its sync points. recomp.py's pre-pass (wii_prepass.flags) finds
    # the callees and callers on the other side of those reads.

    @staticmethod
    def stmt_flags(stmts):
        """(use, kill): the flags statements read before writing, and the
        ones they surely write."""
        use = kill = 0
        for s in stmts:
            reads = 0
            for m in _READ_RE.finditer(_WRITE_RE.sub(' = ', s)):
                reads |= FLAG_BIT[m.group(1)]
            use |= reads & ~kill
            if not _COND_RE.search(s):
                for m in _WRITE_RE.finditer(s):
                    kill |= FLAG_BIT[m.group(1)]
        return use, kill

    def flag_liveness(self, infos, ret_reads=False):
        """The flag reads that cross a sync point.

        Returns:
            [(address, kind, flags, target)]: kind 'entry' (read before set
            from the entry), 'after call' (read after a call before set;
            target the callee, None if indirect) or 'tail call' (with
            ret_reads: a return reads every flag, so a tail call's target
            returns flags for this function).
        """
        succ = self.cfg(infos)
        n = len(infos)
        use, kill, kind = [0] * n, [0] * n, [None] * n
        for k, (ins, stmts, _) in enumerate(infos):
            mn = ins.mnemonic.split(' ')[-1]
            u, d = self.stmt_flags(stmts)
            text = ' '.join(stmts)
            if mn in ('cpuid', 'rdtsc') or 'RT_SETJMP' in text:
                # (cpuid and rdtsc pass the flags through g untouched)
                kind[k] = 'call' if 'RT_SETJMP' in text else None
            elif self.is_call(ins, text):
                kind[k] = 'call'
                u, d = 0, ALL_FLAGS
            elif ret_reads and mn.startswith('ret'):
                u = ALL_FLAGS
            use[k], kill[k] = u, d
        live = _backward(n, succ, use, kill)
        bad = []
        e = self._cfg_index.get(self.entry)
        if e is not None and live[e]:
            bad.append((self.entry, 'entry', live[e], None))
        for k in range(n):
            ins, stmts, falls = infos[k]
            if kind[k] == 'call':
                out = 0
                for s in succ[k]:
                    out |= live[s]
                if out:
                    t = ins.operands[0] if ins.operands else None
                    tgt = (t.imm & 0xFFFFFFFF
                           if t is not None and t.type == X.X86_OP_IMM
                           else None)
                    bad.append((ins.address, 'after call', out, tgt))
            if ret_reads:
                outs = [t for t in self.jump_targets(ins)
                        if t not in self._cfg_index and t in self.ctx.entries]
                nxt = ins.address + ins.size
                if self.falls_out(ins, falls) and nxt in self.ctx.entries:
                    outs.append(nxt)
                for t in outs:
                    bad.append((ins.address, 'tail call', ALL_FLAGS, t))
        return bad

    def flag_scan(self, ret_reads=False):
        return self.flag_liveness(self.instructions(), ret_reads)

    def keeps_flags(self, text):
        """A sync point in a flag-trimmed function that still moves the
        flags: a call or jump into a function that reads them at entry."""
        live = getattr(self.ctx, 'flags_entry_live', ())
        return any(t in live for t in self.targets_in(text))

    # ------------------------------------------------------------ x87 depth
    #
    # In a function that keeps the x87 stack in locals, a sync point moves
    # all eight slots and the top through g. A function's summary for its
    # callers is (need, delta): how many of its caller's slots it reads at
    # entry (_ftol: 1), and how the depth changed when it returns (+1 for a
    # float result). recomp.py finds every summary to a fixpoint
    # (wii_prepass.x87).

    def x87_facts(self, infos):
        """Per instruction: (successors, depth change, slots it needs, call
        (callee; 'indirect'; 'host': cpuid or rdtsc), the functions it jumps
        out to (None: indirect), returns, unknown (it moves the stack in a
        way this cannot follow), hooked)."""
        succ = self.cfg(infos)
        facts = []
        for k, (ins, stmts, falls) in enumerate(infos):
            text = ' '.join(stmts)
            mn = ins.mnemonic.split(' ')[-1]
            off = need = 0
            for m in _X87_TOK.finditer(text):
                t = m.group(0)
                if t == 'fpush(':
                    off += 1
                elif t == 'fpop(':
                    need = max(need, 1 - off)
                    off -= 1
                else:
                    need = max(need, int(m.group(1)) + 1 - off)
            unknown = any(s in text for s in _X87_STATE)
            call, tails = None, []
            if mn in ('cpuid', 'rdtsc'):
                call = 'host'
            elif self.is_call(ins, text):
                if 'rt_call_indirect' in text:
                    call = 'indirect'
                else:
                    t = self.targets_in(text)
                    call = t[0] if t else 'indirect'
            else:
                tails = self.targets_in(text)
                if 'rt_call_indirect' in text:
                    tails.append(None)
            nxt = ins.address + ins.size
            if self.falls_out(ins, falls) and nxt in self.ctx.entries:
                tails.append(nxt)
            facts.append((succ[k], off, need, call, tails, mn == 'ret',
                          unknown, ins.address in self.ctx.hooks))
        return facts

    def x87_scan(self):
        """For recomp.py's pre-passes, nothing emitted: (flag reads that
        cross a sync point, x87 facts, the entry's index, uses the x87)."""
        infos = self.instructions()
        e = next((k for k, (ins, _, _) in enumerate(infos)
                  if ins.address == self.entry), None)
        if getattr(self.ctx, 'x87cmp', False):
            self.cc_has_use = any(
                'fstsw(g)' in ' '.join(st) or 'fenv_store(' in ' '.join(st)
                or 'fsave(' in ' '.join(st) for _, st, _ in infos)
        return (self.flag_liveness(infos), self.x87_facts(infos), e,
                self.uses_x87)

    # ------------------------------------------------------------ x87 cache
    #
    # X87_PUSH and X87_POP rotate the eight locals with the top, so x87_sK
    # always stands for g->st[(top + K) & 7] as this function's code would
    # leave it. g needs only the slots written since the function last met
    # g and still held. After a call only what the callee can change comes
    # back: by its summary; by the top at run time (X87_RESYNC) for one
    # that takes no x87 argument; all of it for an unknown one.

    def x87_dirty(self, infos):
        """(before, after): per instruction, the mask of slots written since
        g was last met and still held (bit K: x87_sK); None if unreached."""
        succ = self.cfg(infos)
        n = len(infos)
        trans = []
        for ins, stmts, _ in infos:
            text = ' '.join(stmts)
            synced = (self.is_call(ins, text)
                      or any(k in text for k in X87_WHOLE))
            toks = [(m.group(0), m.group(1))
                    for m in _X87_DIRTY_TOK.finditer(text)]
            trans.append((synced, ins.address in self.ctx.hooks, toks))

        def step(k, m):
            synced, hooked, toks = trans[k]
            if synced:
                return 0
            if hooked:
                m = 0
            for t, i in toks:
                if t == 'fpush(':
                    m = ((m << 1) & 0xFE) | 1
                elif t == 'fpop(':
                    m >>= 1
                else:
                    m |= 1 << int(i)
            return m

        before = [None] * n
        e = self._cfg_index.get(self.entry)
        if e is None:
            return before, [None] * n
        before[e] = 0
        work = [e]
        while work:
            k = work.pop()
            m = step(k, before[k])
            for s in succ[k]:
                if before[s] is None or (before[s] | m) != before[s]:
                    before[s] = m if before[s] is None else before[s] | m
                    work.append(s)
        return before, [None if before[k] is None else step(k, before[k])
                        for k in range(n)]

    def x87_after(self, callee):
        """The statements that bring the locals up to date after a call of
        callee (None: indirect)."""
        s = '?' if callee is None else x87_class(self.ctx, callee)
        if s == '?':
            return 'X87_RESYNC;'
        if not isinstance(s, tuple):
            return 'X87_LOAD;'
        need, delta = s
        out = ['X87_PUSH(g->st[(x87_top - 1u) & 7u]);'] * max(delta, 0)
        out += ['(void)X87_POP();'] * max(-delta, 0)
        out += [f'x87_s{k} = g->st[(x87_top + {k}u) & 7u];'
                for k in range(max(delta, 0), need + delta)]
        return ' '.join(out + ['X87_CW_LOAD;'])

    def x87_place(self, ins, stmt, slots):
        """stmt with its x87 moves through g placed (slots: the ones to
        store), or None when it has a move this cannot place."""
        mn = ins.mnemonic.split(' ')[-1]
        if mn in ('cpuid', 'rdtsc'):
            return stmt  # the host's: it does not touch the x87
        if any(k in stmt for k in X87_WHOLE):
            return f'X87_STORE_M(0x{slots:02X}u); {stmt} X87_LOAD;'
        stores, loads = _STORE_RE.findall(stmt), _LOAD_RE.findall(stmt)
        if not stores and not loads:
            return stmt
        if len(stores) != 1 or len(loads) > 1:
            return None
        s = _STORE_RE.sub(
            lambda m: m.group(0) + f' X87_STORE_M(0x{slots:02X}u);', stmt)
        if loads:
            if 'RT_SETJMP' in stmt:
                after = 'X87_LOAD;'
            elif 'rt_call_indirect' in stmt:
                after = self.x87_after(None)
            else:
                t = self.targets_in(stmt)
                if not t or mn != 'call':
                    return None
                after = self.x87_after(t[0])
            s = _LOAD_RE.sub(lambda m: m.group(0) + ' ' + after, s)
        return s

    # ------------------------------------------------------------ registers
    #
    # The register locals as a cache of g's: at a sync point only the
    # registers written since the function last met g go to g, and after a
    # call only the ones read before they are written again come back. A
    # store reads what it stores, so the liveness that decides the loads
    # counts the stores as reads. A direct call moves only what its callee
    # reads and changes (regs_across_calls.py, or _ftol's summary), and a
    # return only what the function may change for its callers.

    @staticmethod
    def reg_segment(text):
        """(reads, writes, sure writes) of C text with no sync point in it,
        as register masks."""
        refs, assigned = collections.Counter(), collections.Counter()
        for m in _R_REF.finditer(text):
            refs[m.group(1)] += 1
        for m in _R_ASSIGN.finditer(text):
            assigned[m.group(1)] += 1
        upd = {r for m in _R_UPDATE.finditer(text) for r in m.groups() if r}
        reads = writes = 0
        for r, n in refs.items():
            if n > assigned[r] or r in upd:
                reads |= REG_BIT[r]
        for r in set(assigned) | upd:
            writes |= REG_BIT[r]
        sure = 0 if _COND_RE.search(text) else writes
        return reads, writes, sure

    def call_regs(self, target):
        """(registers a direct call of target stores, registers it may
        change), as masks."""
        if target == getattr(self.ctx, 'ftol_entry', None) and \
                getattr(self.ctx, 'ftol_regs', None):
            return self.ctx.ftol_regs
        rw = self.regs()
        if rw is None or target not in rw[0] or \
                target in getattr(self.ctx, 'wii_opaque', ()):
            return REGS_ALL, REGS_ALL
        w = (rw[0][target] | 0x10) & 0xFF
        return w | (rw[1][target] & 0xFF) | DF, w | DF

    def ret_regs(self):
        """The registers a return stores: what the function may change for
        its callers (regs_across_calls.py W and D)."""
        rw = self.regs()
        if rw is None or self.entry not in rw[0] or \
                self.entry in getattr(self.ctx, 'wii_opaque', ()):
            return REGS_ALL
        d = getattr(self.ctx, 'regs_d', {}).get(self.entry, 0xFF)
        return ((rw[0][self.entry] | d | 0x10) & 0xFF) | DF

    def reg_events(self, ins, stmts, exits_after):
        """An instruction's statements as events, in order:
          ('seg', reads, writes, sure writes),
          ('store', registers the target may read, is a return, control
           comes back after it),
          ('load', conditional, registers it may change, registers g has
           after it),
          ('fatal',).
        A host hook comes first, a fall into another function last."""
        full = REGS_ALL
        ev = []
        if ins.address in self.ctx.hooks:
            ev = [('store', full, False, True), ('load', True, full, full)]
        call_re = re.compile(r'\bREGS_STORE; %s([0-9a-f]{8})\(g\); '
                             r'REGS_LOAD;' % re.escape(self.ctx.prefix))
        for s in stmts:
            pos = 0
            cond = bool(_COND_RE.search(s))
            r, w, ret = full, full, False
            m = call_re.search(s)
            if m and not cond and ins.mnemonic == 'call':
                r, w = self.call_regs(int(m.group(1), 16))
            elif ins.mnemonic.startswith('ret') and 'return;' in s:
                r, ret = self.ret_regs(), True
            for m in _SYNC_RE.finditer(s):
                if m.start() > pos:
                    ev.append(('seg',) + self.reg_segment(s[pos:m.start()]))
                kind = m.group(1) or m.group(2)
                if kind in ('STORE', 'PUT'):
                    back = bool(_LOAD_RE.search(s, m.end()))
                    ev.append(('store', r, ret, back))
                elif kind in ('LOAD', 'GET'):
                    ev.append(('load', cond, w, r | w))
                else:
                    ev.append(('fatal',))
                pos = m.end()
            if pos < len(s):
                ev.append(('seg',) + self.reg_segment(s[pos:]))
        if exits_after:
            ev.append(('store', full, False, False))
        return ev

    def reg_masks(self, infos):
        """Per instruction, the masks of its sync points in order (a store,
        a fatal error: the registers written since g was last met; a load:
        the ones read before written after it), and the entry's load mask.
        (None, None) when the function cannot be followed."""
        succ = self.cfg(infos)
        n = len(infos)
        events = [self.reg_events(ins, stmts, self.falls_out(ins, falls))
                  for ins, stmts, falls in infos]
        # A return also stores what the function's calls stored: a call may
        # have put a value in g that the function restored later.
        stored = 0
        for evs in events:
            for ev in evs:
                if ev[0] == 'store' and ev[3]:
                    stored |= ev[1]
        events = [[('store', ev[1] | stored, True, False)
                   if ev[0] == 'store' and ev[2] else ev for ev in evs]
                  for evs in events]
        e = self._cfg_index.get(self.entry)
        if e is None:
            return None, None

        def forward(k, d, record=None):
            for ev in events[k]:
                if ev[0] == 'seg':
                    d |= ev[2]
                elif ev[0] == 'store':
                    if record is not None:
                        record.append(d & ev[1])
                elif ev[0] == 'fatal':
                    if record is not None:
                        record.append(d)
                elif ev[0] == 'load' and not ev[1]:
                    d &= ~ev[3]
            return d

        d_in = [None] * n
        d_in[e] = 0
        work = [e]
        while work:
            k = work.pop()
            d = forward(k, d_in[k])
            for s in succ[k]:
                if d_in[s] is None or (d_in[s] | d) != d_in[s]:
                    d_in[s] = d if d_in[s] is None else d_in[s] | d
                    work.append(s)
        d_at = [[] for _ in range(n)]
        for k in range(n):
            if d_in[k] is not None:
                forward(k, d_in[k], d_at[k])

        def backward(k, live, record=None):
            stores = list(d_at[k])
            for ev in reversed(events[k]):
                if ev[0] == 'seg':
                    live = (live & ~ev[3]) | ev[1]
                elif ev[0] in ('store', 'fatal'):
                    live |= stores.pop()
                elif ev[0] == 'load':
                    if record is not None:
                        record.append(live & ev[2])
                    if not ev[1]:
                        live &= ~ev[2]
            return live

        preds = [[] for _ in range(n)]
        for k in range(n):
            for s in succ[k]:
                preds[s].append(k)
        l_in = [0] * n
        reach = [d is not None for d in d_in]
        work = [k for k in range(n) if reach[k]]
        while work:
            k = work.pop()
            out = 0
            for s in succ[k]:
                out |= l_in[s]
            v = backward(k, out)
            if v != l_in[k]:
                l_in[k] = v
                work.extend(p for p in preds[k] if reach[p])
        masks = [None] * n
        for k in range(n):
            if not reach[k]:
                continue
            out = 0
            for s in succ[k]:
                out |= l_in[s]
            loads = []
            backward(k, out, loads)
            loads.reverse()
            stores = list(d_at[k])
            seq = []
            for ev in events[k]:
                if ev[0] in ('store', 'fatal'):
                    seq.append(stores.pop(0))
                elif ev[0] == 'load':
                    seq.append(loads.pop(0))
            masks[k] = seq
        return masks, l_in[e]

    # ------------------------------------------------------------ placement

    def sync_flags(self, ins, stmts, exits_after, nf):
        """Per sync point of the instruction, in reg_events' order: whether
        it moves the arithmetic flags."""
        ctx = self.ctx
        hooked = ins.address in ctx.hooks
        out = [True, True] if hooked else []
        mn = ins.mnemonic.split(' ')[-1]
        fast = getattr(ctx, 'flags_calls', False) and not nf
        for s in stmts:
            for m in _SYNC_RE.finditer(s):
                kind = m.group(1) or m.group(2)
                if kind not in ('STORE', 'LOAD', 'PUT', 'GET'):
                    out.append(True)
                elif mn in ('cpuid', 'rdtsc'):
                    out.append(True)  # the flags pass through g untouched
                elif nf:
                    if kind == 'STORE':
                        out.append(self.keeps_flags(s))
                    else:
                        keep = getattr(ctx, 'flags_keep_ret', ())
                        out.append(mn == 'call' and any(
                            t in keep for t in self.targets_in(s)))
                elif fast and mn == 'call' and 'RT_SETJMP' not in s:
                    out.append(self.fast_flags(ins, s, kind))
                else:
                    out.append(True)
        if exits_after:
            nxt = ins.address + ins.size
            out.append(not nf or self.keeps_flags(f'{ctx.prefix}{nxt:08x}(g)'))
        return out

    def fast_flags(self, ins, stmt, kind):
        """flags_across_calls.py's word on a call in a function whose flags
        cross a call: in only to a function that reads them at entry, back
        only where the code after may read them."""
        if kind == 'STORE':
            t = self.targets_in(stmt)
            return 'rt_call_indirect' in stmt or (t and (
                t[0] in self.flag_entry() or
                t[0] in getattr(self.ctx, 'flags_entry_live', ())))
        return flags_across_calls.scan(
            self.ctx, ins.address + ins.size) != flags_across_calls.CLEAN

    @staticmethod
    def place_sync(s, specs, regs):
        """s with its sync points in their final form. specs: (register
        mask, moves the flags) per sync point, consumed from the front."""
        def sub(m):
            mask, flags = specs.pop(0)
            if m.group(2):
                if not regs:
                    return m.group(0)
                return f'RT_{m.group(2)}_M(0x{mask:03X}u, '
            kind = m.group(1)
            if not regs:
                return f'REGS_{kind};' if flags else f'REGS_{kind}_NF;'
            tail = f' FLAGS_{kind};' if flags else ''
            return f'REGS_{kind}_M(0x{mask:03X}u);{tail}'
        return _PLAIN_RE.sub(sub, s)

    # ------------------------------------------------------------ x87 compares
    #
    # fcom, fnstsw ax, test|and|cmp ah (or sahf), jcc: the translation
    # computes C0-C3 in g, builds the status word, and does the flag
    # arithmetic of the test, which the compiler cannot fold. The chain has
    # four outcomes (greater, less, equal, unordered), so the recompiler
    # runs it for each, with every top of the stack. Where the jump does
    # not depend on the top, the chain becomes one C compare and the jump.
    # That is exact where nothing reads what the chain leaves:
    #   * C0-C3: the next fcom writes them before anything reads them. A
    #     sync point reads them only into a function that reads them at
    #     entry, or from one whose callers read what it leaves
    #     (wii_prepass.cc).
    #   * ax: dead after the jump, or left as fnstsw left it.
    #   * the flags the chain writes: dead after the jump.
    # The chain's other instructions must not be jump targets, and the jump
    # stays in the function.

    def cc_exit(self, ins, text, falls, calls=True):
        """(whether a sync point reads C0-C3, its targets (None:
        indirect))."""
        ctx = self.ctx
        mn = ins.mnemonic.split(' ')[-1]
        tg = self.targets_in(text)
        if 'rt_call_indirect' in text:
            tg.append(None)
        nxt = ins.address + ins.size
        if self.falls_out(ins, falls) and nxt in ctx.entries:
            tg.append(nxt)
        use = mn.startswith('ret') and self.entry in ctx.cc_keeps
        if calls:
            use = use or any(t is not None and t in ctx.cc_reads for t in tg)
        return use, tg

    def cc_live(self, infos, succ, calls=True):
        """Per instruction, whether C0-C3 are live before it. calls=False:
        not counting a callee's reads (the pre-pass finds those)."""
        n = len(infos)
        use, kill = [0] * n, [0] * n
        for k, (ins, stmts, falls) in enumerate(infos):
            text = ' '.join(stmts)
            if 'fstsw(g)' in text or 'fenv_store(' in text or \
                    'fsave(' in text:
                use[k] = 1
            elif 'fcom(g,' in text or 'fxam(' in text or \
                    'fenv_load(' in text or 'frstor(' in text:
                kill[k] = 1
            if _SYNC_RE.search(text) or self.falls_out(ins, falls):
                use[k] = use[k] or int(self.cc_exit(ins, text, falls,
                                                    calls)[0])
        return _backward(n, succ, use, kill)

    def cc_scan(self):
        """For the pre-pass: (C0-C3 read at the entry before any write, the
        direct callees with C0-C3 live after their call (None: indirect),
        the direct targets of its tail jumps)."""
        infos = self.instructions()
        succ = self.cfg(infos)
        live = self.cc_live(infos, succ, False)
        e = self._cfg_index.get(self.entry)
        calls, tails = set(), set()
        for k, (ins, stmts, falls) in enumerate(infos):
            text = ' '.join(stmts)
            if not (_SYNC_RE.search(text) or self.falls_out(ins, falls)):
                continue
            tg = self.cc_exit(ins, text, falls)[1]
            if self.is_call(ins, text):
                if any(live[t] for t in succ[k]):
                    calls.update(tg[:1] if tg else [None])
            else:
                tails.update(t for t in tg if t is not None)
        return bool(e is not None and live[e]), calls, tails

    def ax_live(self, infos, succ):
        """Per instruction, whether eax is live before it. A partial write
        keeps the rest, and every sync point reads it."""
        n = len(infos)
        use, kill = [0] * n, [0] * n
        for k, (ins, stmts, falls) in enumerate(infos):
            text = ' '.join(stmts)
            if _SYNC_RE.search(text) or ins.address in self.ctx.hooks or \
                    self.falls_out(ins, falls):
                use[k] = 1
                continue
            try:
                r, w = ins.regs_access()
            except Exception:  # pylint: disable=broad-except
                use[k] = 1
                continue
            rn = {ins.reg_name(x) for x in r}
            wn = {ins.reg_name(x) for x in w}
            if rn & set(_AX_NAMES):
                use[k] = 1
            elif 'eax' in wn:
                kill[k] = 1
        return _backward(n, succ, use, kill)

    def flags_live(self, infos, succ, nf):
        """Per instruction, the flags live before it, as the flag pass
        counts them: the sync points read none where nf, all where not."""
        n = len(infos)
        use, kill = [0] * n, [0] * n
        for k, (ins, stmts, falls) in enumerate(infos):
            text = ' '.join(stmts)
            u, d = self.stmt_flags(stmts)
            if self.is_call(ins, text):
                u, d = 0, ALL_FLAGS
            sync = _SYNC_RE.search(text)
            if (sync and (not nf or self.keeps_flags(text))) or \
                    ins.address in self.ctx.hooks or 'RT_UNIMPL' in text or \
                    self.falls_out(ins, falls):
                u = ALL_FLAGS
            use[k], kill[k] = u, d
        return _backward(n, succ, use, kill)

    def x87cmp_chain(self, infos, k):
        """The chain after the fnstsw ax at infos[k]: (its flag-setting
        instructions' indexes, the jcc's index), or why it is not one."""
        j = k + 1
        ops = []
        while j < len(infos):
            ins = infos[j][0]
            prev = infos[j - 1][0]
            if ins.address != prev.address + prev.size or \
                    ins.address in self.ctx.hooks:
                return 'shape'
            mn = ins.mnemonic
            o = ins.operands
            reg_imm = (len(o) == 2 and o[0].type == X.X86_OP_REG and
                       o[1].type == X.X86_OP_IMM)
            if mn == 'sahf':
                ops.append(j)
            elif reg_imm and mn in _CHAIN_OPS and \
                    ins.reg_name(o[0].reg) in ('ah', 'al', 'ax'):
                ops.append(j)
            elif reg_imm and mn in ('and', 'test') and \
                    ins.reg_name(o[0].reg) == 'eax' and \
                    not o[1].imm & 0xFFFF0000:
                ops.append(j)
            elif mn[0] == 'j' and mn[1:] in _JCC_NEEDS and ops:
                if not self.inside(o[0].imm & 0xFFFFFFFF):
                    return 'shape'
                return ops, j
            else:
                return 'shape'
            j += 1
        return 'shape'

    @staticmethod
    def x87cmp_run(infos, ops, j, ah):
        """The chain on fnstsw's value with this ah: (taken, ax after,
        flags written, eax's upper half cleared), or None."""
        ax = ah << 8
        upper_zero = False
        flags = {}
        for q in ops:
            ins = infos[q][0]
            if ins.mnemonic == 'sahf':
                h = (ax >> 8) & 0xFF
                flags.update(cf=h & 1, pf=(h >> 2) & 1, af=(h >> 4) & 1,
                             zf=(h >> 6) & 1, sf=(h >> 7) & 1)
                continue
            d, s = ins.operands
            r = ins.reg_name(d.reg)
            if r == 'eax':
                # and/test with a 16-bit immediate: ax's flags, the upper
                # half zero
                res, f = x87_flags(ins.mnemonic, ax, s.imm & 0xFFFF, 16)
                flags.update(f)
                if ins.mnemonic == 'and':
                    ax, upper_zero = res, True
                continue
            bits, shift = (16, 0) if r == 'ax' else (
                8, 8 if r == 'ah' else 0)
            m = (1 << bits) - 1
            res, f = x87_flags(ins.mnemonic, (ax >> shift) & m, s.imm & m,
                               bits)
            flags.update(f)
            if ins.mnemonic not in ('test', 'cmp'):
                ax = (ax & ~(m << shift)) | (res << shift)
        c = infos[j][0].mnemonic[1:]
        if any(n not in flags for n in _JCC_NEEDS[c].split()):
            return None
        cf, zf, sf, of, pf = (flags.get(n, 0)
                              for n in ('cf', 'zf', 'sf', 'of', 'pf'))
        taken = {'o': of, 'no': not of, 'b': cf, 'ae': not cf, 'e': zf,
                 'ne': not zf, 'be': cf or zf, 'a': not (cf or zf), 's': sf,
                 'ns': not sf, 'p': pf, 'np': not pf, 'l': sf != of,
                 'ge': sf == of, 'le': zf or sf != of,
                 'g': not zf and sf == of}[c]
        return bool(taken), ax, flags, upper_zero

    def x87cmp_fuse(self, infos, nf):
        """infos with every chain that can be one C compare fused into the
        compare's statements, the chain's other instructions emptied."""
        st = self.ctx.x87cmp_stats
        cands = []
        for k, (ins, stmts, _) in enumerate(infos):
            if k + 1 < len(infos) and _CMP_RE.fullmatch(' '.join(stmts)):
                st['compares'] += 1
                if ' '.join(infos[k + 1][1]) == _FNSTSW:
                    cands.append(k)
        if not cands:
            return infos
        st['chains'] += len(cands)
        succ = self.cfg(infos)
        targets = {t for ins, _, _ in infos for t in self.jump_targets(ins)}
        targets |= set(self.ctx.entries)
        cc = self.cc_live(infos, succ)
        ax = self.ax_live(infos, succ)
        fl = self.flags_live(infos, succ, nf)
        infos = list(infos)
        for k in cands:
            why = self.x87cmp_one(infos, k, succ, targets, cc, ax, fl)
            st['not ' + why if why else 'fused'] += 1
        return infos

    def x87cmp_one(self, infos, k, succ, targets, cc, ax, fl):
        """Fuses the chain from the compare at infos[k] in place. Returns
        None, or why it was left."""
        ins0, stmts0, falls0 = infos[k]
        if ins0.address + ins0.size != infos[k + 1][0].address:
            return 'shape'
        ch = self.x87cmp_chain(infos, k + 1)
        if isinstance(ch, str):
            return ch
        ops, j = ch
        if any(infos[q][0].address in targets for q in range(k + 1, j + 1)):
            return 'shape'
        if any(cc[t] for t in succ[j]):
            return 'cc live'
        out_fl = 0
        for t in succ[j]:
            out_fl |= fl[t]
        taken, finals, written = set(), [], set()
        for o, bits in _CC_BITS.items():
            tk = set()
            for top in range(8):
                # ah's bits 3-5 are the top
                r = self.x87cmp_run(infos, ops, j, bits | (top << 3))
                if r is None:
                    return 'flags'
                tk.add(r[0])
                written |= set(r[2])
                finals.append((o, top, r[1], r[3]))
            if len(tk) != 1:
                return 'top'
            if tk.pop():
                taken.add(o)
        if out_fl & sum(FLAG_BIT[f] for f in written):
            return 'flags live'
        keep_ax = any(ax[t] for t in succ[j])
        base, topm, upper_zero = {}, 0, False
        if keep_ax:
            # ax as the chain leaves it: its value per outcome with the top
            # 0, and the bits the top changes
            base = {o: next(f for o2, t, f, _ in finals if o2 == o and t == 0)
                    for o in _CC_BITS}
            topm = next(f for o2, t, f, _ in finals
                        if o2 == 'gt' and t == 7) ^ base['gt']
            if len({uz for _, _, _, uz in finals}) != 1 or \
                    topm & ~0x3800 or \
                    any(f != base[o2] | ((t << 11) & topm)
                        for o2, t, f, _ in finals):
                return 'ax changed'
            upper_zero = finals[0][3]
        m = _CMP_RE.fullmatch(' '.join(stmts0))
        new = [s for s in stmts0 if s.startswith('uint32_t A = ')]
        new.append(f'double xa_ = ST(0), xb_ = {m.group(1)};')
        new += [p for p in m.group(2).split(' ') if p]
        jt = infos[j][0].operands[0].imm & 0xFFFFFFFF
        goto = self.goto(jt, infos[j][0].address)
        if keep_ax:
            v = (f"(xa_ > xb_ ? 0x{base['gt']:X}u : "
                 f"xa_ < xb_ ? 0x{base['lt']:X}u : "
                 f"xa_ == xb_ ? 0x{base['eq']:X}u : 0x{base['un']:X}u)")
            if topm:
                v += f' | ((x87_top << 11) & 0x{topm:X}u)'
            keep = '' if upper_zero else '(eax & 0xFFFF0000u) | '
            new.append(f'eax = {keep}{v};')
            self.ctx.x87cmp_stats['fused_ax'] += 1
        cond = _COND[frozenset(taken)]
        if cond == '1':
            new.append(goto)
        elif cond is not None:
            new.append(f'if ({cond}) {goto}')
        infos[k] = (ins0, new, falls0)
        for q in range(k + 1, j + 1):
            infos[q] = (infos[q][0], [], infos[q][2])
        return None

    # ------------------------------------------------------------ constants

    def konst(self, memop, kind):
        """An absolute operand in the image's read-only data that nothing
        relocates, as the literal of its bytes (XI_RECOMP_RDATA). The
        loader checks each such word (table.c rt_rdata_check). Else None."""
        ranges = getattr(self.ctx, 'rdata_ranges', None)
        m = memop.mem
        if not ranges or m.base or m.index or \
                m.segment not in (0, X.X86_REG_DS):
            return None
        n, fmt = _KONST[kind]
        a = m.disp & 0xFFFFFFFF
        if not any(lo <= a and a + n <= hi for lo, hi in ranges):
            return None
        if any(r in self.ctx.rdata_relocs for r in range(a - 3, a + n)):
            return None
        for spots in getattr(self.ctx, 'patches', {}).values():
            if any(a + i in spots for i in range(n)):
                return None
        b = bytes(self.ctx.read(a, n))
        self.ctx.rdata_folds[(a, n)] = b
        return fmt % int.from_bytes(b, 'little')

    def fcw_guard(self, ins, opc):
        """XI_RECOMP_FRCW: after a load of the control word from memory
        (fldenv, fldcw, frstor), the check that its precision is not 24-bit,
        which the translation then never rounds to. fnstenv keeps PC;
        fninit and fnsave set 64-bit."""
        op, modrm = opc
        reg = (modrm >> 3) & 7
        if not getattr(self.ctx, 'frcw', False) or modrm >> 6 == 3 or \
                (op, reg) not in ((0xD9, 4), (0xD9, 5), (0xDD, 4)):
            return []
        return [f'RT_FCW_GUARD(g->fcw, 0x{ins.address:X}u);']

    # ------------------------------------------------------------ translation

    def instructions(self):
        """(ins, C statements, falls through) per instruction, with the
        native loops and products x86c.py puts in."""
        infos = self.emit()
        infos = self.native_loops(infos)
        return self.mat_entry(infos)

    def wii_translate(self, infos, plan_of, to_locals):
        """The function's C with the cuts. plan_of(infos) gives
        x87_slots.py's plan or None; to_locals is x86c.x87_locals."""
        ctx = self.ctx
        self.flag_violations = (self.flag_liveness(infos)
                                if getattr(ctx, 'flags_nf', False) else [])
        nf = (getattr(ctx, 'flags_nf', False) and not self.flag_violations
              and self.entry not in getattr(ctx, 'flags_keep_ret', ()))
        if getattr(ctx, 'x87cmp', False) and self.uses_x87:
            infos = self.x87cmp_fuse(infos, nf)
        plan = plan_of(infos) if self.uses_x87 else None
        place = (self.uses_x87 and plan is None and
                 getattr(ctx, 'x87_mode', '') == 'trim')
        sync = getattr(ctx, 'wii_sync', False)
        regs = sync and getattr(ctx, 'regs_mode', '') == 'trim'
        body = entry_load = None
        tries = [(place, regs), (place, False), (False, regs),
                 (False, False)]
        for p, r in dict.fromkeys(tries):
            body, entry_load = self.wii_body(infos, nf, plan, p, r, sync)
            if body is not None:
                place, regs = p, r
                break
        self.x87_placed, self.regs_placed = place, regs
        load = (f'REGS_LOAD_M(0x{entry_load:03X}u); FLAGS_LOAD;'
                if regs else 'REGS_LOAD;')
        out = [f'void {ctx.prefix}{self.entry:08x}(Guest* g)', '{']
        if plan:
            out += ['    REGS_DECL; X87S_DECL;', f'    {load} X87S_LOAD;']
        elif place:
            out += ['    REGS_DECL;', f'    {load} X87_LOAD;']
        else:
            out += ['    REGS_DECL;', f'    {load}']
        if self.insns and self.insns[0].address != self.entry:
            out.append(f'    goto L_{self.entry:08x};')
            self.labels.add(self.entry)
        for item in body:
            if isinstance(item, tuple):
                label, ins = item
                if ins.address in self.labels:
                    out.append(label + ' ;')
            else:
                out.append(item)
        out.append('}')
        frcw = getattr(ctx, 'frcw', False)
        if plan:
            self.used_x87_slots = True
            if frcw:
                out = [s.replace('fr_cw(x87_cw, ', 'fr_keep(') for s in out]
            return out
        if not self.uses_x87:
            return out
        return to_locals(out, place, frcw)

    def wii_body(self, infos, nf, plan, place, regs, sync):
        """(the body's lines, with labels as (label, ins); the entry's load
        mask), or (None, None) when a move cannot be placed."""
        slots, after = self.x87_dirty(infos) if place else (None, None)
        rmasks, entry_load = (self.reg_masks(infos) if regs
                              else (None, REGS_ALL))
        if regs and rmasks is None:
            return None, None
        self.cfg(infos)
        specs = []

        def finish(s):
            if not sync:
                return s
            n = len(_PLAIN_RE.findall(s))
            if n > len(specs):
                raise Unplaceable()
            return self.place_sync(s, specs, regs)

        def put(ins, s, held):
            if not place:
                return s
            r = self.x87_place(ins, s, held or 0)
            if r is None:
                raise Unplaceable()
            return r

        def spec_list(k):
            ins, stmts, falls = infos[k]
            fl = self.sync_flags(ins, stmts, self.falls_out(ins, falls), nf)
            if not regs:
                return [(None, f) for f in fl]
            rm = rmasks[k] if rmasks[k] is not None else [REGS_ALL] * len(fl)
            if len(rm) != len(fl):
                raise Unplaceable()
            return list(zip(rm, fl))

        def exit_line(k, prev, line):
            line = plan.tail(prev.address, line) if plan else line
            return finish(put(prev, line, after and after[k]))

        body = []
        prev_falls_to = prev = None
        try:
            for k, (ins, stmts, falls) in enumerate(infos):
                if prev_falls_to is not None and prev_falls_to != ins.address:
                    body.append(exit_line(k - 1, prev, '    ' + self.goto(
                        prev_falls_to, None)))
                if specs:
                    raise Unplaceable()
                if sync:
                    specs[:] = spec_list(k)
                body.append((f'L_{ins.address:08x}:', ins))
                if plan:
                    stmts = plan.rewrite(ins.address, stmts)
                elif place:
                    stmts = [put(ins, s, slots[k]) for s in stmts]
                hook = self.ctx.hooks.get(ins.address)
                if hook:
                    # A host hook point (recomp.py --hooks): the host sees
                    # and may change the guest's state here.
                    self.ctx.hooked.add(ins.address)
                    if place:
                        line = ('    if (rt_hook_%s) { REGS_STORE; '
                                'X87_STORE_M(0x%02Xu); rt_hook_%s(g); '
                                'REGS_LOAD; X87_LOAD; }' % (
                                    hook, slots[k] or 0, hook))
                    else:
                        line = ('    if (rt_hook_%s) { REGS_STORE; '
                                'rt_hook_%s(g); REGS_LOAD; }' % (hook, hook))
                    body.append(finish(line))
                stmts = [finish(s) for s in stmts]
                body.append(f'    /* {ins.address:08x}: {ins.mnemonic} '
                            f'{ins.op_str} */')
                if stmts:
                    body.append('    {')
                    body += ['        ' + s for s in stmts]
                    body.append('    }')
                prev_falls_to = ins.address + ins.size if falls else None
                prev = ins
            if prev_falls_to is not None:
                body.append(exit_line(len(infos) - 1, prev, '    ' + self.goto(
                    prev_falls_to, None)))
            if specs:
                raise Unplaceable()
        except Unplaceable:
            return None, None
        return body, entry_load
