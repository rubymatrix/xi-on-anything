"""The Wii's translation cuts, over the whole program (see wii_cuts.py).

recomp.py calls setup() when it reads the image, run() before it
translates, and report() and rdata_table() after. Each pre-pass scans
every function once and stores its findings on the Program, where
wii_cuts.WiiCuts reads them:

  * flags: the functions that read their caller's flags at entry, and the
    ones whose callers read the flags they return with.
  * cc: the same for the x87's C0-C3 (the compare fusion).
  * x87: every function's x87 summary (need, delta), to a fixpoint over
    the calls, and the functions that take no x87 argument.
  * ftol: what a call of _ftol reads and changes.
"""
import collections
import re
import struct

import wii_cuts
import x86c

# A host wrap of _ftol reads esp (and st0) and writes eax, edx and esp.
FTOL_WRAP_READS, FTOL_WRAP_WRITES = 0x010, 0x015


def setup(prog, pe):
    """Sets the cuts' switches on prog, from the environment."""
    prog.wii = wii_cuts.ON
    if not prog.wii:
        return
    prog.flags_nf = wii_cuts.FLAGS
    prog.regs_mode = 'trim' if wii_cuts.REGS else ''
    prog.wii_sync = wii_cuts.FLAGS or wii_cuts.REGS
    prog.flags_calls = x86c.FLAGS_CALLS
    prog.flags_entry_live, prog.flags_keep_ret = set(), set()
    prog.x87_mode = 'trim' if wii_cuts.X87 else ''
    prog.x87_summaries, prog.x87_abi = {}, set()
    prog.x87_unknown_callees = set()
    prog.x87cmp = wii_cuts.X87CMP
    prog.cc_reads, prog.cc_keeps = set(), set()
    prog.x87cmp_stats = collections.Counter()
    prog.frcw = wii_cuts.FRCW
    if wii_cuts.RDATA and not wii_cuts.FRCW:
        raise SystemExit('XI_RECOMP_RDATA needs XI_RECOMP_FRCW: fr_keep '
                         'keeps the literals\' products from fusing')
    prog.rdata = wii_cuts.RDATA
    prog.rdata_ranges, prog.rdata_relocs = (readonly_data(prog, pe)
                                            if prog.rdata else ([], set()))
    prog.rdata_folds = {}
    prog.ftol_sum = wii_cuts.FTOL
    prog.ftol_entry = prog.ftol_regs = None
    prog.wii_opaque = set()


def readonly_data(prog, pe):
    """([lo, hi) of the image's read-only, not executable data less its
    data directories, the addresses the relocation directory relocates)."""
    ranges = []
    for s in pe.sections:
        c = s.Characteristics
        if c & 0x40 and not c & 0x80000000 and not c & 0x20000000:
            lo = prog.base + s.VirtualAddress
            ranges.append((lo, lo + s.Misc_VirtualSize))
    for d in pe.OPTIONAL_HEADER.DATA_DIRECTORY:
        if not (d.VirtualAddress and d.Size):
            continue
        lo, hi = prog.base + d.VirtualAddress, prog.base + d.VirtualAddress
        hi += d.Size
        out = []
        for a, b in ranges:
            if hi <= a or lo >= b:
                out.append((a, b))
                continue
            if a < lo:
                out.append((a, lo))
            if hi < b:
                out.append((hi, b))
        ranges = out
    relocs = set(prog.relocs)
    d = pe.OPTIONAL_HEADER.DATA_DIRECTORY[5]  # the base relocations
    off, end = d.VirtualAddress, d.VirtualAddress + d.Size
    while d.Size and off + 8 <= end:
        page, size = struct.unpack_from('<II', prog.image, off)
        if size < 8:
            break
        for k in range((size - 8) // 2):
            e = struct.unpack_from('<H', prog.image, off + 8 + 2 * k)[0]
            if e >> 12 == 3:
                relocs.add(prog.base + page + (e & 0xFFF))
        off += size
    return sorted(ranges), relocs


def translator(prog, e):
    prog.referenced = set()
    return x86c.FunctionTranslator(prog, e, prog.functions[e])


def run(prog, patched, module):
    """The pre-passes, before any function is translated."""
    if module:
        # FFXiMain's table.c alone carries the words for the loader to
        # check, and the module has no _ftol of its own.
        prog.rdata, prog.rdata_ranges, prog.ftol_sum = False, [], False
    prog.wii_opaque = set(prog.wraps) | set(patched)
    scans, cc_uses = {}, {}
    if prog.flags_nf or prog.x87_mode or prog.x87cmp or prog.ftol_sum:
        for e in sorted(prog.entries):
            t = translator(prog, e)
            scans[e] = t.x87_scan()
            cc_uses[e] = getattr(t, 'cc_has_use', False)
    if prog.flags_nf:
        flags(prog, scans)
    if prog.x87cmp:
        cc(prog, scans, cc_uses)
    if prog.x87_mode or prog.ftol_sum:
        x87(prog, scans, patched)
    if prog.ftol_sum:
        ftol(prog, patched)


def flags(prog, scans):
    """The functions that read their caller's flags at entry (a call or jump
    into one keeps the flags), and the ones whose callers read the flags
    they return with (their returns keep them), closed over the calls and
    tail calls those make before returning."""
    entry_live, keep_ret, work = set(), set(), []
    for e in sorted(prog.entries):
        for a, kind, _, tgt in scans[e][0]:
            if kind == 'entry':
                entry_live.add(e)
            elif tgt is not None:
                work.append(tgt)
            else:
                print(f'FLAGS: {a:08x} reads a flag after an indirect call: '
                      'the flags stay at every sync point')
                prog.flags_nf = False
                return
    while work:
        f = work.pop()
        if f in keep_ret or f not in prog.functions:
            continue
        keep_ret.add(f)
        for a, kind, _, tgt in translator(prog, f).flag_scan(ret_reads=True):
            if kind == 'entry':
                continue
            if tgt is None:
                print(f'FLAGS: {a:08x} returns flags through an indirect '
                      'call: the flags stay at every sync point')
                prog.flags_nf = False
                return
            work.append(tgt)
    prog.flags_entry_live, prog.flags_keep_ret = entry_live, keep_ret
    print(f'FLAGS: {len(entry_live)} functions read their caller\'s flags, '
          f'{len(keep_ret)} return flags their callers read')


def cc(prog, scans, cc_uses):
    """The functions that read C0-C3 at entry before any fcom writes them
    (prog.cc_reads), and the ones whose callers read the C0-C3 they return
    with (prog.cc_keeps), closed over their calls and tail calls."""
    callers = collections.defaultdict(set)
    for e, (_, facts, _, _) in scans.items():
        for fa in facts:
            calls = [fa[3]] if isinstance(fa[3], int) else []
            for c in calls + [t for t in fa[4] if t]:
                callers[c].add(e)
    readers = {e for e, u in cc_uses.items() if u}
    found_r, found_k = set(), set()
    prog.cc_reads, prog.cc_keeps = found_r, found_k
    for e in sorted(readers):
        if translator(prog, e).cc_scan()[0]:
            found_r.add(e)
    work = set(readers)
    for r in found_r:
        work |= callers[r]
    while work:
        e = work.pop()
        _, live_calls, tails = translator(prog, e).cc_scan()
        new = set(live_calls)
        if None in new:
            print(f'X87CMP: {e:08x} reads C0-C3 after an indirect call: no '
                  'compare is fused')
            prog.x87cmp = False
            return
        if e in found_k:
            new |= set(tails)
        for c in new:
            if c in prog.entries and c not in found_k:
                found_k.add(c)
                work.add(c)


def x87(prog, scans, patched):
    """Every function's x87 summary, to a fixpoint over the calls. A callee
    not known yet, or that never returns, ends its caller's path there.
    Functions the host may replace or a patch changes have none."""
    facts, uses = {}, set()
    for e in sorted(prog.entries):
        _, f, k, x87_used = scans[e]
        facts[e] = (f, k)
        if x87_used:
            uses.add(e)
    prog.x87_unknown_callees = set(prog.wraps) | set(patched)
    entry = ftol_candidate(prog, patched) if prog.ftol_sum else None
    if entry is not None:
        prog.x87_unknown_callees.discard(entry)  # the wrap does as its body
    summaries = {}
    changed = []
    for _ in range(64):
        changed = []
        for e, (f, k) in facts.items():
            need, delta, _, _ = wii_cuts.x87_summary(
                f, k, summaries, prog.x87_unknown_callees)
            s = None if need is None else (
                (need, delta) if delta is not None else 'noreturn')
            if s != summaries.get(e, 'noreturn'):
                changed.append(e)
                if s == 'noreturn':
                    summaries.pop(e, None)
                else:
                    summaries[e] = s
        if not changed:
            break
    for e in changed:
        summaries[e] = None
    prog.x87_summaries = summaries
    prog.ftol_entry = entry
    # The functions that read nothing of their caller's stack: no x87 code
    # of their own, and every callee takes no x87 argument. They may leave
    # a float on it (X87_RESYNC tells at run time). The greatest such set.
    unknown = prog.x87_unknown_callees

    def zero_need(c, abi):
        s = summaries.get(c, 'noreturn')
        return c in abi or s == 'noreturn' or (
            isinstance(s, tuple) and s[0] == 0 and c not in unknown)

    abi = {e for e in facts if e not in uses}
    callees = {}
    for e, (f, _) in facts.items():
        callees[e] = {c for fa in f for c in ([fa[3]] if isinstance(
            fa[3], int) else []) + [t for t in fa[4] if t]}
    again = True
    while again:
        again = False
        for e in list(abi):
            if not all(zero_need(c, abi) for c in callees[e]):
                abi.discard(e)
                again = True
    prog.x87_abi = abi
    known = sum(1 for s in summaries.values() if s is not None)
    print(f'X87: {len(uses)} of {len(facts)} functions use the x87; '
          f'summaries known for {known}, {len(abi)} take no x87 argument')


def ftol_candidate(prog, patched):
    """The entry of _ftol: its wrap (builds.json wraps "ftol"), else the one
    function with its bytes (x86c.FTOL_BYTES). None, with a note, if there
    is none or a patch changes it."""
    e = next((a for a, name in prog.wraps.items() if name == 'ftol'), None)
    if e is None:
        found = [a for a in sorted(prog.entries)
                 if bytes(prog.read(a, len(x86c.FTOL_BYTES))) ==
                 x86c.FTOL_BYTES]
        e = found[0] if len(found) == 1 else None
    if e is None or e in patched:
        print('FTOL: no single _ftol to take: its calls move everything')
        return None
    return e


def ftol(prog, patched):
    """What a call of _ftol moves: of the x87, its summary (it takes st0
    and pops it); of the registers, what its body reads at entry and
    stores at its returns, with what a host wrap reads and writes. The body
    must be a leaf whose register moves are known, else only the x87 part
    holds."""
    e = prog.ftol_entry
    if e is None:
        return
    if prog.x87_summaries.get(e) != (1, -1):
        print(f'FTOL: _ftol ({e:08x}) has the x87 summary '
              f'{prog.x87_summaries.get(e)!r}, not (1, -1): its calls move '
              'everything')
        prog.ftol_entry = None
        return
    if e in patched or prog.regs_mode != 'trim':
        return
    text = '\n'.join(translator(prog, e).translate())
    loads = re.findall(r'REGS_LOAD_M\(0x([0-9A-F]+)u\)', text)
    stores = re.findall(r'REGS_STORE_M\(0x([0-9A-F]+)u\)', text)
    if len(loads) != 1 or not stores or re.search(
            r'\bREGS_(LOAD|STORE)(_NF)?;|RT_[A-Z]+_M\(|rt_call_indirect|'
            r'rt_hook_', text):
        print(f'FTOL: _ftol ({e:08x}) is not a leaf whose register moves '
              'are known: its calls move every register')
        return
    reads = int(loads[0], 16) | FTOL_WRAP_READS
    writes = FTOL_WRAP_WRITES
    for s in stores:
        writes |= int(s, 16)
    prog.ftol_regs = (reads, writes)
    print(f'FTOL: a call of _ftol ({e:08x}) stores registers {reads:03x}, '
          f'reloads {writes:03x}')


def report(prog, done):
    """One line per cut: what the translation has of it."""
    if not prog.wii:
        return
    if prog.x87cmp:
        st = prog.x87cmp_stats
        nots = ', '.join(f'{k[4:]} {v}' for k, v in sorted(st.items())
                         if k.startswith('not ')) or 'none'
        print(f"X87CMP: {st['compares']} compares, {st['chains']} with "
              f"fnstsw ax after; fused {st['fused']} ({st['fused_ax']} keep "
              f"ax); left: {nots}")
    text = [line for lines in done.values() for line in lines]
    if prog.frcw:
        keep = sum(line.count('fr_keep(') for line in text)
        guards = sum(line.count('RT_FCW_GUARD(') for line in text)
        print(f'FRCW: {keep} x87 results kept as they are, {guards} control '
              'word loads checked')
    if prog.ftol_entry is not None:
        call = f'f_{prog.ftol_entry:08x}(g);'
        calls = sum(line.count(call) for line in text)
        print(f'FTOL: {calls} calls of _ftol')
    if prog.rdata:
        lit = re.compile(r'rt_kf(?:32|64)\(|\(double\)\(int(?:32|16)_t\)0x')
        sites = sum(len(lit.findall(line)) for line in text)
        print(f'RDATA: {sites} x87 operands as literals, of '
              f'{len(prog.rdata_folds)} read-only words')


def rdata_table(prog):
    """table.c's read-only words the translation has as literals, and
    rt_rdata_check, which the loader calls (runtime/portable/winapi/pe.c,
    under XI_WII_TRANSLATION). Empty when no cut is on."""
    if not prog.wii:
        return ''
    folds = sorted(prog.rdata_folds.items())
    out = ['/* The image\'s read-only words this translation has as '
           'literals: (address, size,\n * low word, high word). The loader '
           'checks them. */\n',
           'static const uint32_t rt_rdata_folds[] = {\n']
    for (a, n), b in folds:
        b8 = bytes(b).ljust(8, b'\0')
        lo = int.from_bytes(b8[:4], 'little')
        hi = int.from_bytes(b8[4:], 'little')
        out.append(f'    0x{a:08X}u, {n}, 0x{lo:08X}u, 0x{hi:08X}u,\n')
    if not folds:
        out.append('    0,\n')
    out.append('};\nstatic const unsigned rt_rdata_fold_count = %d;\n\n'
               % len(folds))
    out.append(
        'int rt_rdata_check(void)\n{\n'
        '    for (unsigned i = 0; i < rt_rdata_fold_count; ++i) {\n'
        '        const uint32_t *k = rt_rdata_folds + 4 * i;\n'
        '        const uint32_t a = k[0] + rt_reloc_delta;\n'
        '        const uint32_t lo = k[1] == 2 ? rd16(a) : rd32(a);\n'
        '        const uint32_t hi = k[1] == 8 ? rd32(a + 4) : 0;\n'
        '        if (lo != k[2] || hi != k[3]) {\n'
        '            rt_log("[recomp] the image\'s read-only word at %08x '
        'is %08x %08x, this translation has %08x %08x: refused\\n",\n'
        '                   k[0], hi, lo, k[3], k[2]);\n'
        '            return 0;\n'
        '        }\n'
        '    }\n'
        '    return 1;\n'
        '}\n\n')
    return ''.join(out)
