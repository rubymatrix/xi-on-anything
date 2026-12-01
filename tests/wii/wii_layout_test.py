"""Tests tools/wii_layout.py on a small program.

The program is wii_layout_test_a.c and wii_layout_test_b.c. The test makes
up a profile of it, has the tool write an order from it, links the program
in that order, and checks with the tool's compare that the two links are the
same program. The compare must also catch a changed instruction, a call to
another function and a pointer to another function.

A build script calls check(out, link, run, skip, relocs):
  link(order or None, name, relocs) links the program in the default order
      or the order file's and returns its ELF and map;
  run(elf), when given, runs it and returns its output (qemu-ppc, for a
      big-endian PowerPC Linux build);
  skip names sections the compare leaves out (a Linux link's .eh_frame,
      .eh_frame_hdr and build-id: the Wii's link has none).

It needs pyelftools, as tools/wii_layout.py does.
"""
from __future__ import annotations

import io
import struct
import sys
from pathlib import Path

from elftools.elf.elffile import ELFFile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
import wii_layout  # pylint: disable=wrong-import-position

PASSED, FAILED = [], []

# (samples, leaf, callers out to main), by function name and file
STACKS = [
    (60, ('step', 'wii_layout_test_b.c'),
     ['lt_hot_mix', 'lt_warm_walk', 'lt_driver', 'main']),
    (40, ('lt_hot_mix', None), ['lt_warm_walk', 'lt_driver', 'main']),
    (10, ('lt_warm_walk', None), ['lt_driver', 'main']),
    (5, ('lt_fib', None), ['lt_fib', 'lt_driver', 'main']),
    (3, ('step', 'wii_layout_test_a.c'), ['lt_driver', 'main']),
]
COUNTS = {
    'step@b': 60,
    'lt_hot_mix': 40,
    'lt_warm_walk': 10,
    'lt_fib': 5,
    'step@a': 3
}


def ok(name, cond, detail=''):
    """Records and prints one check."""
    (PASSED if cond else FAILED).append(name)
    mark = 'ok  ' if cond else 'FAIL'
    print(f'  {mark} {name}' + (f': {detail}' if detail and not cond else ''))


def func(funcs, name, file=None):
    """(start, size) of a function of the ELF; a static one by its file."""
    for start, size, n, f in funcs:
        if n == name and (file is None or (f or '').endswith(file)):
            return start, size
    where = file or ''
    raise SystemExit(f'layout-test: no function {name} {where} in the '
                     'program')


def write_log(path, funcs):
    """A profile as wl_profile.py reads it: the leaf's pc, no link
    register, return addresses inside the callers."""

    def at(name, file=None):
        return func(funcs, name, file)[0] + 8

    lines = [
        'WLPROF 1 hz=500 tbhz=60750000 depth=10 samples=118 total=118 '
        'dropped=0 late=0 thread=1 note=made up'
    ]
    tick = 0
    for n, leaf, callers in STACKS:
        words = [at(*leaf), 0] + [at(c) for c in callers]
        for _ in range(n):
            tick += 121500  # 2 ms
            lines.append('WLPS ' + ' '.join(f'{w:x}' for w in [tick, 1] +
                                            words))
    Path(path).write_text('\n'.join(lines) + '\n', encoding='utf-8')
    return dict(COUNTS)


def patched(src, dst, edits):
    """A copy of the ELF with words of .text or .data changed. edits are
    (address, function of the old word)."""
    data = bytearray(Path(src).read_bytes())
    with open(src, 'rb') as f:
        elf = ELFFile(f)
        secs = [(s['sh_addr'], s['sh_size'], s['sh_offset'])
                for s in elf.iter_sections()
                if s['sh_flags'] & 2 and s['sh_type'] != 'SHT_NOBITS']
    for addr, fn in edits:
        for a, n, off in secs:
            if a <= addr < a + n:
                p = off + addr - a
                old = struct.unpack('>I', data[p:p + 4])[0]
                data[p:p + 4] = struct.pack('>I', fn(old) & 0xffffffff)
                break
        else:
            raise SystemExit(f'layout-test: {addr:#x} is in no section')
    Path(dst).write_bytes(data)
    return dst


def word(img, addr):
    """The big-endian word at addr in an image's sections."""
    for start, size, data, _ in img.sections.values():
        if data is not None and start <= addr < start + size:
            return struct.unpack_from('>I', data, addr - start)[0]
    raise SystemExit(f'layout-test: {addr:#x} in no section')


def keep(e):
    """An edit for patched() that gives the masked bits of (address, word,
    mask) back."""
    addr, old, mask = e
    return [(addr, lambda w: (w & ~mask) | (old & mask))]


def stale_edits(elf0, map0, elf1, map1):
    """Three edits of the ordered link B that leave an address as the
    default link A had it, where its target moved.

    They are lt_table's pointer in .data, a call (bl), and a function's
    address loaded by lis/addi (both halves). Returns {what: the edit for
    patched(), or None when this link has no such place}.
    """
    a, b = wii_layout.Image(elf0, map0), wii_layout.Image(elf1, map1)
    ra = {(a.where(p, tag=False), t): p
          for p, t, *_ in wii_layout.relocations(elf0)}
    rb = wii_layout.relocations(elf1)

    def first(types, where_ok, mask):
        for p, t, _, v, ad in rb:
            pl = b.where(p, tag=False)
            if (t not in types or not where_ok(pl, (v + ad) & 0xffffffff) or
                    (pl, t) not in ra):
                continue
            pa = ra[(pl, t)]
            if t in (4, 6):
                # A half: the word holding it, the other half kept.
                pw, pwa = p & ~3, pa & ~3
                m = 0xffff if p & 2 else 0xffff0000
            else:
                pw, pwa, m = p, pa, mask
            wa, wb = word(a, pwa), word(b, pw)
            if wa & m != wb & m:
                return pw, wa, m
        return None

    def moved_code(_, t):
        return b.where(t, tag=False)[0] == 'in'

    out = {}
    e = first((1,), lambda pl, t: pl[0] == 'sec' and pl[1] == '.data' and
              moved_code(pl, t), 0xffffffff)
    out['pointer in .data left as the default link had it'] = e and keep(e)
    e = first((10,), lambda pl, t: pl[0] == 'in' and moved_code(pl, t),
              0x03fffffc)
    out['call left as the default link had it'] = e and keep(e)
    lo = first((4,), lambda pl, t: pl[0] == 'in' and moved_code(pl, t),
               0xffff)
    edits = None
    if lo:
        # Its lis: the last ADDR16_HA before it, within 16 instructions.
        # Both halves get A's bits.
        edits = keep(lo)
        ha = [q for q, t, *_ in rb if t == 6 and lo[0] - 64 <= q < lo[0] + 4]
        hpa = ra.get((b.where(ha[-1], tag=False), 6)) if ha else None
        if hpa is not None:
            m2 = 0xffff if ha[-1] & 2 else 0xffff0000
            hw = (ha[-1] & ~3, word(a, hpa & ~3), m2)
            if hw[0] == lo[0]:
                both = (lo[0], (lo[1] & lo[2]) | (hw[1] & m2), lo[2] | m2)
                edits = keep(both)
            else:
                edits += keep(hw)
    out['lis/addi address left as the default link had it'] = edits
    return out


def first_call(elf, start, size):
    """The address of the first bl in [start, start + size), or None."""
    data = Path(elf).read_bytes()
    with open(elf, 'rb') as f:
        t = ELFFile(f).get_section_by_name('.text')
        base, off = t['sh_addr'], t['sh_offset']
    for a in range(start, start + size, 4):
        p = off + a - base
        w = struct.unpack('>I', data[p:p + 4])[0]
        if w >> 26 == 18 and w & 1:
            return a
    return None


def retarget(at, to):
    """An edit for patched(): the branch at `at` made to go to `to`."""
    return [(at, lambda w: (w & 0xfc000003) | ((to - at) & 0x03fffffc))]


def check_order(order, map0):
    """The order: the sampled functions densest first, then the ones only on
    the stacks. Returns the order's section names."""
    entries = wii_layout.order_entries(order)
    secs = {(s.name, s.member()): s for s in wii_layout.parse_map(map0)}

    def sec_size(key):
        name, file = key.split('@') if '@' in key else (key, None)
        return [
            s for (n, m), s in secs.items() if n == '.text.' + name and
            (file is None or m.endswith(f'wii_layout_test_{file}.c.o'))
        ][0].size

    want = sorted(COUNTS, key=lambda k: -COUNTS[k] / sec_size(k))
    got = []
    for pat, name in entries:
        short = name.rsplit('.', 1)[-1]  # .text.startup.main: main
        if short == 'step':
            short += '@' + ('b' if '_b.c.o' in pat else 'a')
        got.append(short)
    ok('order: the sampled functions, densest first', got[:5] == want,
       f'{got[:5]} != {want}')
    ok('order: then the callers seen only on the stacks',
       got[5:] == ['lt_driver', 'main'], str(got[5:]))
    statics = sum(1 for p, n in entries
                  if n == '.text.step' and p.startswith('*/'))
    ok('order: the two static step()s named with their files', statics == 2,
       str(entries))
    return [n for _, n in entries]


def check_link(order, names, map0, map1):
    """The link in that order: those sections first, in that order."""
    n, found, want_n, lead, _, _ = wii_layout.placed(order, map1)
    ok('link: the order\'s sections first in .text, in its order',
       lead == want_n == n == found == 7,
       f'{lead} of {want_n} ({n} lines, {found} found)')
    first = sorted(wii_layout.parse_map(map1), key=lambda s: s.addr)
    first = [s.name for s in first if s.size][:7]
    ok('link: the map agrees', first == names, str(first))
    _, _, want0, lead0, _, _ = wii_layout.placed(order, map0)
    ok('link: the default link is not in that order', lead0 < want0,
       f'{lead0} of {want0}')


def check_compare(out, links, skip, relocs):
    """The same program, and a different one caught."""
    elf0, map0, elf1, map1 = links

    def cmp(e, m, buf=None):
        return wii_layout.compare(elf0,
                                  map0,
                                  e,
                                  m,
                                  out=buf or sys.stdout,
                                  skip=skip,
                                  need_relocs=relocs)

    buf = io.StringIO()
    same = cmp(elf1, map1, buf)
    print(buf.getvalue(), end='')
    ok('compare: the two links are the same program', same)
    if relocs:
        ok('compare: by the relocations the links kept (--emit-relocs)',
           '(by the relocations)' in buf.getvalue(),
           buf.getvalue().splitlines()[-1])
    f1 = wii_layout.elf_functions(elf1)
    hot = func(f1, 'lt_hot_mix')
    bad = patched(elf1, out / 'bad-insn.elf', [(hot[0] + 4, lambda w: w ^ 1)])
    ok('compare: a changed instruction is caught', not cmp(bad, map1))
    # lt_driver's first bl made to call lt_cold_tail instead.
    bl = first_call(elf1, *func(f1, 'lt_driver'))
    cold = func(f1, 'lt_cold_tail')[0]
    caught = False
    if bl is not None:
        bad = patched(elf1, out / 'bad-call.elf', retarget(bl, cold))
        caught = not cmp(bad, map1)
    ok('compare: a call to another function is caught', caught)
    # lt_table[0], a pointer in .data, made to point at lt_fib.
    with open(elf1, 'rb') as f:
        symtab = ELFFile(f).get_section_by_name('.symtab')
        tab = symtab.get_symbol_by_name('lt_table')[0]['st_value']
    fib = func(f1, 'lt_fib')[0]
    bad = patched(elf1, out / 'bad-pointer.elf', [(tab, lambda w: fib)])
    ok('compare: a pointer to another function is caught', not cmp(bad, map1))
    if relocs:
        check_stale(out, links, skip, cold)


def check_stale(out, links, skip, cold):
    """Addresses the link should have changed and did not.

    B's field is given A's bits where its target moved: the same words in
    both links, which a check of only the words that differ cannot see.
    """
    elf0, map0, elf1, map1 = links

    def caught(bad):
        return not wii_layout.compare(
            elf0, map0, bad, map1, out=io.StringIO(), skip=skip)

    for what, edit in stale_edits(elf0, map0, elf1, map1).items():
        if edit is None:
            ok(f'compare: {what}: found in the program', False,
               'none in this link')
            continue
        name = 'stale-' + what.split()[0].replace('/', '-') + '.elf'
        ok(f'compare: {what} caught', caught(patched(elf1, out / name, edit)))
    # A call in an input section of .text not named .text*: crtbegin's
    # .fini, else an .init, made to call lt_cold_tail. A compare of only the
    # words that differ would leave those sections out.
    rel1 = wii_layout.relocations(elf1) or []
    img1 = wii_layout.Image(elf1, map1)
    calls = [
        pl for pl, t, *_ in rel1 if t == 10 and img1.where(pl)[0] == 'in' and
        not img1.where(pl)[1][0].startswith('.text')
    ]
    call = next((pl for pl in calls if img1.where(pl)[1][0] == '.fini'),
                calls[0] if calls else None)
    if call is None:
        ok('compare: a call in a .fini or .init input section: found in the '
           'program', False)
    else:
        bad = patched(elf1, out / 'bad-fini.elf', retarget(call, cold))
        ok(f'compare: a call in {img1.where(call)[1][0]} to another function '
           'caught', caught(bad))


def check(out, link, run=None, skip=(), relocs=True):
    """Runs every check. Returns True when all passed.

    relocs: the links keep their relocations (link(order, name, relocs)) and
    the compare checks every address by them, with the stale-address cases.
    False for big-endian PowerPC Linux, a static glibc link whose IFUNC
    calls go through stubs the linker adds (their relocations name the
    function, the call the stub). There only the words that differ are
    checked and both links are run.
    """
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    elf0, map0 = link(None, 'default', relocs)
    write_log(out / 'profile.log', wii_layout.elf_functions(elf0))
    order = out / 'order.ld'
    wii_layout.main([
        'order',
        str(elf0),
        str(out / 'profile.log'), '--map',
        str(map0), '-o',
        str(order)
    ])
    names = check_order(order, map0)
    elf1, map1 = link(order, 'ordered', relocs)
    check_link(order, names, map0, map1)
    check_compare(out, (elf0, map0, elf1, map1), skip, relocs)

    # Without the relocations only the words that differ are checked: the
    # compare says so and fails.
    e0, m0 = link(None, 'default-norel', False) if relocs else (elf0, map0)
    e1, m1 = link(order, 'ordered-norel', False) if relocs else (elf1, map1)
    buf = io.StringIO()
    r = wii_layout.compare(e0, m0, e1, m1, out=buf, skip=skip)
    ok('compare: links without relocations refused (the words that differ '
       'alone are not a proof)', not r and 'no relocations' in buf.getvalue(),
       buf.getvalue())
    ok('compare: ... and their words that differ each an address of the same '
       'place',
       wii_layout.compare(e0,
                          m0,
                          e1,
                          m1,
                          out=io.StringIO(),
                          skip=skip,
                          need_relocs=False))
    # An order file whose path has a comma: the link must take it as one
    # argument (-Xlinker, not -Wl, which splits it).
    comma = out / 'order,comma.ld'
    comma.write_bytes(order.read_bytes())
    try:
        _, map2 = link(comma, 'ordered-comma', relocs)
        placed = wii_layout.placed(comma, map2)
        ok('link: an order file with a comma in its path',
           placed[3] == placed[2] == 7, f'{placed[3]} of {placed[2]}')
    except (SystemExit, Exception) as e:  # pylint: disable=broad-except
        ok('link: an order file with a comma in its path', False, repr(e))

    if run:
        a, b = run(elf0), run(elf1)
        ok('run: the two links print the same lines',
           a == b and 'layout-test table ok' in a, f'{a!r} / {b!r}')
    total = len(PASSED) + len(FAILED)
    print(f'layout-test: {len(PASSED)} of {total} passed' +
          (f'; failed: {FAILED}' if FAILED else ''))
    return not FAILED
