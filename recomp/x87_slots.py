"""Keeps the x87 stack in fixed locals by depth.

This replaces x87_locals' eight rotating locals where a function allows it.

FFXiMain's x87 code follows MSVC's convention. The x87 stack is empty at
every call, since a callee may use all eight registers. On return it is
empty or holds the result in ST0. In a function whose stack depth at each
instruction is known and the same on every path, two costs go away:
  * The whole-stack copy x87_locals does around every call and return
    (X87_STORE/X87_LOAD: eight doubles, the top and the control word each
    way). This was 31% of the hottest translated code in the Switch's
    profile.
  * The shift of all eight locals at every push.

The scheme:
  * The value at depth k is the local x87_r<k>. ST(i) at depth d is
    x87_r<d-1-i>. A push at depth d writes x87_r<d>. A pop reads
    x87_r<d-1>.
  * A call, at depth 0, gives the callee the top and the control word. It
    reads back ST0 if the callee returned a float. That is decided by what
    the code after the call does first on every path: reads ST0 (fstp,
    fcomp, fadd...), or pushes or leaves the stack alone. All paths must
    agree.
  * A return or a jump into another function, at depth 0 or 1, stores the
    top, the control word, and ST0 at depth 1.
  * g->top at entry is x87_t0. Everything else is relative to it.

plan() returns None, and the function keeps x87_locals' scheme, when it
has:
  * a depth that differs between paths,
  * a read below its own entry (a value left by its caller),
  * a call with values on the stack,
  * an exit deeper than 1,
  * whole-state helpers (fsave, frstor, fenv, fxam, the top moved by hand),
  * or a host hook.

After every call, RT_X87_CHECK(cond, addr) checks that the callee left the
top where the plan expects (guest.h). Otherwise a wrong guess about a float
return would go unseen.
"""
import re

WHOLE = ('fenv_load(', 'fenv_store(', 'fsave(', 'frstor(', 'fxam(', 'g->top', 'g->st', 'X87_', 'x87_')
TOKEN = re.compile(r'ST\(([0-7])\)|fpush\(g, |fpop\(g\)|fstsw\(g\)')


class NoPlan(Exception):
    pass


def calls_re(prefix):
    """Matches a call as x86c.py emits it.

    The form is REGS_STORE(_CALL); <fn>(g) or rt_call_indirect(g, t);
    REGS_LOAD(_CALL);
    """
    fn = r'(?:%s[0-9a-f]{8}\(g\)|rt_call_indirect\(g, t\))' % re.escape(prefix)
    return re.compile(r'((?:REGS_STORE(?:_CALL)?|REGS_PUT\(0x[0-9A-F]+u\));) (%s;) ((?:REGS_LOAD(?:_CALL)?|REGS_GET\(0x[0-9A-F]+u\));)' % fn)


def exits_re(prefix):
    """Matches a return, a tail call or an indirect jump."""
    fn = r'(?:%s[0-9a-f]{8}\(g\)|rt_call_indirect\(g, t\))' % re.escape(prefix)
    return re.compile(r'((?:REGS_STORE(?:_CALL)?|REGS_PUT\(0x[0-9A-F]+u\));)( (?:%s; )?return;)' % fn)


def simulate(text, d):
    """Returns the depth after text's stack operations, starting at d.

    Raises:
        NoPlan: text reads below the function's own pushes.
    """
    for m in TOKEN.finditer(text):
        t = m.group(0)
        if t.startswith('ST('):
            if int(m.group(1)) >= d:
                raise NoPlan('reads below its pushes')
        elif t.startswith('fpush'):
            d += 1
        elif t.startswith('fpop'):
            if d < 1:
                raise NoPlan('pops below its pushes')
            d -= 1
    if d > 8:
        raise NoPlan('deeper than 8')
    return d


def first_use(text):
    """Returns 'read' or 'push', whichever text does first, or None."""
    for m in TOKEN.finditer(text):
        t = m.group(0)
        if t.startswith('ST(') or t.startswith('fpop'):
            return 'read'
        if t.startswith('fpush'):
            return 'push'
    return None


class Plan:
    def __init__(self, fn, insns, stmts, falls, succ_of, prefix, effect_of=lambda target: None):
        """Plans the depth of every x87 instruction in a function.

        Args:
            insns: The function's instructions.
            stmts: stmts[a] is what x86c.py emitted for the instruction at a.
            falls: falls[a] says whether it falls through.
            succ_of: succ_of(ins) gives its jump targets in the function.
            effect_of: effect_of(entry) gives what that function does to
                the depth (net_effect), or None if unknown.
        """
        self.prefix = prefix
        self.effect_of = effect_of
        self.target = re.compile(r'%s([0-9a-f]{8})\(g\)' % re.escape(prefix))
        self.call = calls_re(prefix)
        self.exit = exits_re(prefix)
        self.by = {i.address: i for i in insns}
        self.stmts = stmts
        self.falls = falls
        self.succ_of = succ_of
        self.text = {a: ' '.join(s) for a, s in stmts.items()}
        for a, t in self.text.items():
            if any(w in t for w in WHOLE):
                raise NoPlan('whole-state x87 at %08x' % a)
        self.calls = {}  # call address -> (depth before, depth after)
        # Calls the function leaves right after, whatever they did to the
        # stack (see call_depths).
        self.loose = set()
        self.depth = {}
        self._infer = {}
        self.analyze(fn)

    def is_call(self, a):
        return bool(self.call.search(self.text[a]))

    def call_depths(self, a, d):
        """Returns (before, after) depths for the call at a, made at depth d.

        Uses what the callee does to the depth when known. MSVC's helpers
        take their argument on the stack, and __ftol2 pops it. Otherwise,
        from an empty stack, it uses what the code after the call does
        first: reading ST0 means a float came back.
        """
        m = self.target.search(self.call.search(self.text[a]).group(0))
        eff = self.effect_of(int(m.group(1), 16)) if m else None
        nxt = self.by[a].address + self.by[a].size
        if eff is not None:
            after = d + eff
            if after < 0 or after > 8:
                raise NoPlan('a call at %08x leaves %d on the stack' % (a, after))
            # Exact, since the code after may push before it uses a float
            # the call returned.
            return d, after
        if d != 0:
            raise NoPlan('a call at %08x with %d on the x87 stack' % (a, d))
        found = self.infer(nxt)
        if found == {'out'}:
            # Every path leaves the function before touching the stack
            # (`call [vtable+n]; ret`). A float the callee returned would be
            # this function's, and whether it did is unknown. Mark it loose:
            # the top comes back from g unchecked, so the return passes it
            # on. No x87 code runs after it here.
            self.loose.add(a)
            return 0, 0
        # Paths that use the stack decide. A float the call returned then
        # leaves at depth 1.
        found.discard('out')
        if len(found) > 1:
            raise NoPlan('a call before %08x returns a float on one path, not on another' % nxt)
        return 0, found.pop() if found else 0

    def infer(self, start, _unused=None):
        """Returns the set of what the paths from start do first.

        1 means it reads ST0 (a float came back). 0 means it pushes or
        makes a call. 'out' means it leaves the function. The set is empty
        when no path touches the stack or leaves.
        """
        found = set()
        seen = set()
        work = [start]
        while work:
            a = work.pop()
            if a in seen:
                continue
            seen.add(a)
            if a not in self.by:
                # Into another function, which may take the float on.
                found.add('out')
                continue
            t = self.text[a]
            use = first_use(t)
            if use == 'read':
                found.add(1)
            elif use == 'push' or self.is_call(a):
                found.add(0)
            elif self.exit.search(t):
                # A return or tail jump. A float the call returned would be
                # this function's.
                found.add('out')
            else:
                if self.falls[a]:
                    work.append(a + self.by[a].size)
                work.extend(self.succ_of(self.by[a]))
        return found

    def analyze(self, fn):
        if fn not in self.by:
            raise NoPlan('no instruction at the entry')
        self.depth[fn] = 0
        work = [fn]
        while work:
            a = work.pop()
            d = self.depth[a]
            t = self.text[a]
            after = simulate(t, d)
            ins = self.by[a]
            nxt = []
            if self.is_call(a):
                self.calls[a] = self.call_depths(a, d)
                after = self.calls[a][1]
            for m in self.exit.finditer(t):
                if simulate(t[:m.start()], d) > 1:
                    raise NoPlan('an exit at %08x deeper than 1' % a)
            if self.falls[a]:
                nxt.append(ins.address + ins.size)
            nxt += self.succ_of(ins)
            for n in nxt:
                if n not in self.by:
                    if after > 1:
                        raise NoPlan('a jump out at %08x deeper than 1' % a)
                    continue
                if n in self.depth:
                    if self.depth[n] != after:
                        raise NoPlan('depths %d and %d meet at %08x' % (self.depth[n], after, n))
                else:
                    self.depth[n] = after
                    work.append(n)
        for a, t in self.text.items():
            if a not in self.depth:
                if TOKEN.search(t):
                    # Not reached from the entry (another entry's code in
                    # this one's ranges), so its depth is unknown.
                    raise NoPlan('x87 code at %08x not reached from the entry' % a)
                if self.exit.search(t) or self.is_call(a):
                    self.depth[a] = 0

    # ---------------------------------------------------------------- the rewrite

    def out(self, d):
        """Returns what an exit at depth d stores."""
        s = 'g->top = (x87_t0 - %du) & 7u; g->fcw = (uint16_t)x87_cw;' % d
        if d == 1:
            s += ' g->st[(x87_t0 - 1u) & 7u] = x87_r0;'
        return s

    def rewrite(self, a, stmts):
        """Rewrites x86c.py's statements for a to use the depth's locals."""
        d = [self.depth.get(a, 0)]
        before, after = self.calls.get(a, (0, 0))

        def sub(m):
            if m.group('call'):
                # Values on the stack go to g for the callee. What it leaves
                # comes back.
                give = ''.join(' g->st[(x87_t0 - %du) & 7u] = x87_r%d;' % (k + 1, k) for k in range(before))
                give += ' g->top = (x87_t0 - %du) & 7u; g->fcw = (uint16_t)x87_cw;' % before
                back = 'x87_cw = g->fcw;'
                back += ''.join(' x87_r%d = g->st[(x87_t0 - %du) & 7u];' % (k, k + 1) for k in range(after))
                if a in self.loose:
                    back += ' x87_t0 = g->top & 7u;'
                else:
                    back += ' RT_X87_CHECK(g->top == ((x87_t0 - %du) & 7u), 0x%08Xu);' % (after, a)
                return '%s%s %s %s %s' % (m.group('cs'), give, m.group('cf'), m.group('cl'), back)
            if m.group('es'):
                return '%s %s%s' % (m.group('es'), self.out(d[0]), m.group('er'))
            if m.group('st') is not None:
                return 'x87_r%d' % (d[0] - 1 - int(m.group('st')))
            t = m.group(0)
            if t.startswith('fpush'):
                d[0] += 1
                return 'x87_r%d = (' % (d[0] - 1)
            if t.startswith('fpop'):
                d[0] -= 1
                return '(x87_r%d)' % d[0]
            if t.startswith('fstsw'):
                return 'fstsw_top(g, (x87_t0 - %du) & 7u)' % d[0]
            return t

        fn = r'(?:%s[0-9a-f]{8}\(g\)|rt_call_indirect\(g, t\))' % re.escape(self.prefix)
        pat = re.compile(
            r'(?P<call>(?P<cs>(?:REGS_STORE(?:_CALL)?|REGS_PUT\(0x[0-9A-F]+u\));) (?P<cf>%s;) (?P<cl>(?:REGS_LOAD(?:_CALL)?|REGS_GET\(0x[0-9A-F]+u\));))'
            r'|(?P<es>(?:REGS_STORE(?:_CALL)?|REGS_PUT\(0x[0-9A-F]+u\));)(?P<er> (?:%s; )?return;)'
            r'|ST\((?P<st>[0-7])\)|fpush\(g, |fpop\(g\)|fstsw\(g\)' % (fn, fn))
        out = []
        # In order, as the depth carries from one statement to the next.
        for line in stmts:
            # The control word is the local one (fldcw, fnstcw) until the
            # stores added here give it back to g.
            s = pat.sub(sub, line.replace('g->fcw', 'x87_cw'))
            s = s.replace('fr(g, ', 'fr_cw(x87_cw, ')
            for f in ('frnd', 'fist16', 'fist32', 'fist64'):
                s = s.replace(f + '(g, ', f + '_cw(x87_cw, ')
            out.append(s)
        return out

    def tail(self, a_prev, line):
        """Rewrites a jump out emitted after a_prev, between instructions.

        This is x86c.py's goto at a fall-through into another function.
        """
        d = simulate(self.text[a_prev], self.depth.get(a_prev, 0)) if a_prev in self.text else 0
        if a_prev in self.calls:
            d = self.calls[a_prev][1]
        return re.sub(r'((?:REGS_STORE(?:_CALL)?|REGS_PUT\(0x[0-9A-F]+u\));)( (?:\w+\(g(?:, t)?\); )?return;)',
                      lambda m: '%s %s%s' % (m.group(1), self.out(d), m.group(2)), line)


# Why the last plan() returned None, for recomp.py's --stats and tests.
last_reason = None


def net_effect(fn, insns, stmts, falls, succ_of, prefix):
    """Returns the function's change in stack depth from entry to return.

    -1 if it pops its argument, +1 if it returns a float, else 0. None if
    it makes calls or tail jumps, uses the whole state, or returns at
    different depths.
    """
    by = {i.address: i for i in insns}
    text = {a: ' '.join(s) for a, s in stmts.items()}
    call, exit_ = calls_re(prefix), exits_re(prefix)
    if fn not in by or any(any(w in t for w in WHOLE) or call.search(t) for t in text.values()):
        return None
    depth = {fn: 0}
    work = [fn]
    ends = set()
    while work:
        a = work.pop()
        d = depth[a]
        for m in TOKEN.finditer(text[a]):
            tok = m.group(0)
            d += 1 if tok.startswith('fpush') else -1 if tok.startswith('fpop') else 0
        for m in exit_.finditer(text[a]):
            if m.group(2) != ' return;':
                # A tail jump: the other function's effect counts too.
                return None
            ends.add(d)
        nxt = ([a + by[a].size] if falls[a] else []) + succ_of(by[a])
        for n in nxt:
            if n not in by:
                ends.add(d)
            elif n not in depth:
                depth[n] = d
                work.append(n)
            elif depth[n] != d:
                return None
    return ends.pop() if len(ends) == 1 else None


def plan(fn, insns, stmts, falls, succ_of, prefix, effect_of=lambda target: None):
    """Returns a Plan, or None if the function keeps x87_locals' scheme."""
    global last_reason
    try:
        return Plan(fn, insns, stmts, falls, succ_of, prefix, effect_of)
    except NoPlan as e:
        last_reason = str(e)
        return None
