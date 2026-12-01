#!/usr/bin/env python3
"""Orders the Wii DOL's .text by a console profile, and checks the link.

Each function is its own input section (-ffunction-sections), so the order
of the DOL's code is the linker's to choose. ld's --section-ordering-file
puts a list of sections first in .text, in that order. This tool writes the
list from a profile and checks what the link did with it.

  wii_layout.py order <profile elf> <log> --map <map> [--from S] [--secs N]
                [-o platforms/wii/layout/crowd.ld]
        the order file. First the functions the profile sampled (WLPS lines
        in a console log, read with the ELF of the run), densest first:
        their own samples per byte. Then the functions seen only on the
        stacks, in the order a depth-first walk up the call graph reaches
        them, callers by how often they called. --map is the link map of
        the build the order is for.
  wii_layout.py placed <order file> <map>
        how many of the order's sections the link put first in .text, in
        the order's order.
  wii_layout.py fit <profile elf> <log> <elf>... [--from S] [--secs N]
        a static estimate for each ELF: the share of the profile's samples
        in L1I and L2 lines past their set's ways (Broadway: 32 KB 8-way
        L1I, 256 KB 2-way L2), with the sampled functions where that ELF
        has them.
  wii_layout.py compare <elf A> <map A> <elf B> <map B>
        checks that two links of the same objects in two orders are the
        same program. With the relocations the links kept (--emit-relocs),
        every relocation must have its partner at the same place in the
        other link, of the same type, to the same target, with the bits
        its target gives. Every byte no relocation covers must match.
        Without relocations only the words that differ are checked, and
        the compare fails. Exits 1 on any difference.
"""
from __future__ import annotations

import argparse
import bisect
import fnmatch
import hashlib
import os
import re
import struct
import sys
from collections import Counter, defaultdict
from pathlib import Path

sys.path.insert(
    0,
    str(Path(__file__).resolve().parent.parent / 'third_party/xiwl/tools'))
import wl_profile  # pylint: disable=wrong-import-position

# The symbol a layout build defines (--defsym) to the order file's hash, for
# the `layout` lever. A default build leaves it undefined (0), so it is the
# one value two links may differ in.
TAG = 'xi_wii_layout'


# --- the link map ---------------------------------------------------------
class Sec:
    """An input section of .text in a link map.

    file is the object, or archive(member).
    """
    __slots__ = ('name', 'addr', 'size', 'file', 'syms', 'n')

    def __init__(self, name, addr, size, file):
        self.name, self.addr, self.size, self.file = name, addr, size, file
        self.syms, self.n = [], 0

    @property
    def key(self):
        return (self.name, self.file, self.n)

    def base(self):
        """The file as a linker script names it: *lib.a:member or */obj.o."""
        m = re.match(r'(.*)\((.*)\)$', self.file)
        if m:
            return '*' + os.path.basename(m.group(1)) + ':' + m.group(2)
        return '*/' + os.path.basename(self.file)

    def member(self):
        m = re.match(r'.*\((.*)\)$', self.file)
        return m.group(1) if m else os.path.basename(self.file)


HEX = r'0x[0-9a-fA-F]+'


def parse_map(path, output='.text'):
    """The input sections of an ld map's output section, by address."""
    secs = []
    inside = False
    pending = None
    seen = Counter()

    def add(name, addr, size, file):
        s = Sec(name, int(addr, 16), int(size, 16), file.strip())
        s.n = seen[(s.name, s.file)]
        seen[(s.name, s.file)] += 1
        secs.append(s)

    with open(path, encoding='utf-8', errors='replace') as f:
        for line in f:
            line = line.rstrip('\n')
            if not inside:
                if re.match(re.escape(output) + r'\s+' + HEX + r'\s+' + HEX,
                            line):
                    inside = True
                continue
            if line and not line[0].isspace():
                break  # the next output section
            if pending is not None:
                m = re.match(r'\s+(' + HEX + r')\s+(' + HEX + r')\s+(.+)$',
                             line)
                if m:
                    add(pending, *m.groups())
                pending = None
                continue
            m = re.match(
                r' (\.\S+)\s+(' + HEX + r')\s+(' + HEX + r')\s+(.+)$', line)
            if m:
                add(*m.groups())
                continue
            m = re.match(r' (\.\S+)$', line)
            if m:
                pending = m.group(1)
                continue
            m = re.match(r'\s{8,}(' + HEX + r')\s+([A-Za-z_.$][\w.$@]*)$',
                         line)
            if m and secs and '=' not in line:
                secs[-1].syms.append((int(m.group(1), 16), m.group(2)))
    if not inside:
        raise SystemExit(f'{path}: no {output} output section')
    return secs


# --- the profile's ELF ----------------------------------------------------
def elf_functions(path):
    """(start, size, name, file) of the ELF's code symbols.

    file is the source file a local symbol came from (its STT_FILE), None
    for a global.
    """
    # pylint: disable-next=import-outside-toplevel
    from elftools.elf.elffile import ELFFile
    out = []
    with open(path, 'rb') as stream:
        elf = ELFFile(stream)
        symtab = elf.get_section_by_name('.symtab')
        current = None
        for s in symtab.iter_symbols():
            kind = s['st_info']['type']
            if kind == 'STT_FILE':
                current = s.name
                continue
            if (kind not in ('STT_FUNC', 'STT_NOTYPE') or not s.name or
                    s['st_shndx'] in ('SHN_UNDEF', 'SHN_ABS')):
                continue
            if kind == 'STT_NOTYPE' and (
                    s.name.startswith(('$', '.')) or
                    not isinstance(s['st_shndx'], int) or
                    not elf.get_section(s['st_shndx'])['sh_flags'] & 0x4):
                continue
            local = s['st_info']['bind'] == 'STB_LOCAL'
            out.append((s['st_value'], s['st_size'], s.name,
                        current if local else None))
    return out


def profile_counts(elf, log, start_s, secs, which=-1):
    """Self samples and call edges by the ELF's symbol index.

    which picks one of the log's profiles, the last by default. Samples
    count from start_s, for secs seconds (0: to the end).
    """
    funcs = elf_functions(elf)
    # Names are indices into funcs, so static functions of one name in
    # different files stay apart.
    symbols = wl_profile.Symbols(
        (start, size, str(i)) for i, (start, size, _, _) in enumerate(funcs))
    with open(log, encoding='utf-8', errors='replace') as f:
        profiles = wl_profile.parse_dump(f)
    if not profiles:
        raise SystemExit(f'{log}: no WLPS samples')
    prof = profiles[which]
    tb = prof.timebase
    lo = int(start_s * tb)
    hi = lo + int(secs * tb) if secs else None
    selfc, edges, onstack = Counter(), Counter(), Counter()
    unknown = wl_profile.UNKNOWN
    used = 0
    for sample in prof.samples:
        if sample.tick < lo or (hi is not None and sample.tick >= hi):
            continue
        used += 1
        names = [n for _, n in wl_profile.stack_of(sample, symbols)]
        if names[0] != unknown:
            selfc[int(names[0])] += 1
        for n in set(names):
            if n != unknown:
                onstack[int(n)] += 1
        for callee, caller in set(zip(names, names[1:])):
            if unknown not in (callee, caller) and callee != caller:
                edges[(int(caller), int(callee))] += 1
    return funcs, selfc, edges, onstack, used, prof


# --- the order ------------------------------------------------------------
def stem(path):
    b = os.path.basename(path)
    for suffix in ('.o', '.c', '.S', '.s', '.cpp'):
        if b.endswith(suffix):
            b = b[:-len(suffix)]
    return b


def resolver(secs):
    by_name = defaultdict(list)
    by_sym = defaultdict(list)
    for s in secs:
        by_name[s.name].append(s)
        for _, n in s.syms:
            by_sym[n].append(s)

    def resolve(name, file):
        """The map's input sections a profile ELF's function is.

        By its section's name, else by a global symbol the map lists in a
        section (assembly in a plain .text). A static one is narrowed to its
        file.
        """
        cands = []
        bare = name[:-5] if name.endswith('.cold') else name
        for sec in ('.text.' + name, '.text.unlikely.' + bare,
                    '.text.startup.' + name, '.text.hot.' + name):
            cands += by_name.get(sec, [])
        if not cands:
            cands = by_sym.get(name, [])
        if len(cands) > 1 and file:
            st = stem(file)
            narrowed = [
                c for c in cands if re.search(
                    r'(^|[_\-/])' + re.escape(st) + r'(\.c)?\.o$', c.member())
            ]
            cands = narrowed or cands
        return cands

    return resolve, by_name


def pattern(sec, by_name):
    """The order file's line for one input section.

    By its name alone when the build has one section of that name; with its
    file when several files have one (static functions of one name) or when
    it is a whole file's plain .text.
    """
    if sec.name in ('.text', '.init') or len(by_name[sec.name]) > 1:
        return f'{sec.base()}({sec.name})'
    return f'*({sec.name})'


def make_order(funcs, selfc, edges, secs, plain_max=16384):
    """The sections in order.

    First those with samples of their own, densest first. Then, after all of
    them so that cold callers do not dilute the hot part, those seen only on
    the stacks, in the order a depth-first walk up the call graph from each
    sampled section first reaches them.
    """
    resolve, by_name = resolver(secs)
    sec_of = {}
    missing = []
    for i in set(selfc) | {c for c, _ in edges} | {c for _, c in edges}:
        _, _, name, file = funcs[i]
        # A plain .text moves its whole file: only a small assembly file's.
        cands = [
            c for c in resolve(name, file) if c.name != '.init' and
            (c.name != '.text' or c.size <= plain_max)
        ]
        if cands:
            sec_of[i] = tuple(c.key for c in cands)
        elif i in selfc:
            missing.append((selfc[i], name))
    by_key = {s.key: s for s in secs}
    gself = Counter()
    for i, n in selfc.items():
        if i in sec_of:
            gself[sec_of[i]] += n
    gedge = Counter()
    for (a, b), n in edges.items():
        if a in sec_of and b in sec_of and sec_of[a] != sec_of[b]:
            gedge[(sec_of[a], sec_of[b])] += n

    def size(g):
        return max(1, sum(by_key[k].size for k in g))

    first = sorted(gself,
                   key=lambda g:
                   (-gself[g] / size(g), -gself[g], by_key[g[0]].addr))
    callers = defaultdict(Counter)
    for (a, b), n in gedge.items():
        callers[b][a] += n
    placed_ = set(first)
    order = list(first)
    stack = []
    for g in first:
        stack.append(g)
        while stack:
            h = stack.pop()
            ups = [
                a for a, _ in sorted(callers[h].items(),
                                     key=lambda kv:
                                     (-kv[1], by_key[kv[0][0]].addr))
                if a not in placed_
            ]
            for a in ups:
                placed_.add(a)
                order.append(a)
            # Depth first: the first caller's callers next.
            stack.extend(reversed(ups))
    return order, by_key, by_name, gself, missing, len(first)


def write_order(path, order, by_key, by_name, header):
    lines = []
    seen = set()
    for g in order:
        for k in g:
            p = pattern(by_key[k], by_name)
            if p not in seen:
                seen.add(p)
                lines.append(p)
    body = (''.join('/* ' + h + ' */\n' for h in header) + '.text : {\n' +
            ''.join('  ' + p + '\n' for p in lines) + '}\n')
    Path(path).parent.mkdir(parents=True, exist_ok=True)
    Path(path).write_text(body, encoding='utf-8')
    return lines


# --- what the link did ----------------------------------------------------
def order_entries(path):
    """(file pattern, section name) of each of the order file's lines."""
    out = []
    for line in Path(path).read_text(encoding='utf-8').splitlines():
        line = re.sub(r'/\*.*?\*/', '', line).strip()
        if not line or line.startswith('.text') or line == '}':
            continue
        m = re.match(r'^(\S*?)\((\S+)\)$', line)
        if m:
            out.append((m.group(1), m.group(2)))
    return out


def file_matches(pat, sec):
    if pat in ('*', ''):
        return True
    if ':' in pat:
        arch, member = pat.split(':', 1)
        m = re.match(r'(.*)\((.*)\)$', sec.file)
        return (bool(m) and fnmatch.fnmatchcase(m.group(1), arch) and
                fnmatch.fnmatchcase(m.group(2), member))
    return fnmatch.fnmatchcase(sec.file, pat)


def placed(order_path, map_path):
    """What the link did with an order file.

    Returns (entries, entries the map has, sections they name, leading
    sections in the order's order, their bytes, .text's first address).
    """
    entries = order_entries(order_path)
    secs = [s for s in parse_map(map_path) if s.size]
    by_name = defaultdict(list)
    for s in secs:
        by_name[s.name].append(s)
    want = []  # the sections each entry names, in the entries' order
    found = 0
    for pat, name in entries:
        hits = [s for s in by_name.get(name, []) if file_matches(pat, s)]
        if hits:
            found += 1
        want += sorted(hits, key=lambda s: s.addr)
    # The run from .text's start of wanted sections in the wanted order. The
    # linker keeps one entry's sections in the order it meets them, so this
    # is stricter than comparing each entry as a set.
    lead = 0
    lead_bytes = 0
    pos = {s.key: n for n, s in enumerate(want)}
    last = -1
    for s in secs:
        if s.key not in pos or pos[s.key] < last:
            break
        last = pos[s.key]
        lead += 1
        lead_bytes += s.size
    return (len(entries), found, len(want), lead, lead_bytes,
            secs[0].addr if secs else 0)


# --- the equivalence of two links -----------------------------------------
class Image:
    """An ELF's allocated sections and its .text's input sections."""

    def __init__(self, elf_path, map_path):
        # pylint: disable-next=import-outside-toplevel
        from elftools.elf.elffile import ELFFile
        self.sections = {}
        with open(elf_path, 'rb') as stream:
            elf = ELFFile(stream)
            for s in elf.iter_sections():
                if s['sh_flags'] & 0x2 and s['sh_size']:  # SHF_ALLOC
                    data = s.data() if s['sh_type'] != 'SHT_NOBITS' else None
                    self.sections[s.name] = (s['sh_addr'], s['sh_size'], data,
                                             bool(s['sh_flags'] & 0x4))
            symtab = elf.get_section_by_name('.symtab')
            # A default link leaves the weak reference undefined: 0.
            self.tag = 0
            for sym in symtab.get_symbol_by_name(TAG) or []:
                self.tag = sym['st_value']
        self.inputs = [s for s in parse_map(map_path) if s.size]
        self.inputs.sort(key=lambda s: s.addr)
        self.starts = [s.addr for s in self.inputs]
        self.ranges = sorted(
            (a, a + n, name) for name, (a, n, _, _) in self.sections.items())
        self.rstarts = [r[0] for r in self.ranges]

    def where(self, addr, physical=False, tag=True):
        """A place both links agree on for an address.

        ('in', input section, offset) in .text, ('sec', section, offset)
        elsewhere, ('abs', addr) outside the program. With tag, the layout
        symbol's value is that symbol, for the compare without relocations.
        """
        if tag and addr == self.tag:
            return ('tag', TAG)
        i = bisect.bisect_right(self.starts, addr) - 1
        # One past a section's end counts too: a loop's end pointer.
        if i >= 0 and addr <= self.inputs[i].addr + self.inputs[i].size:
            s = self.inputs[i]
            return ('in', s.key, addr - s.addr)
        j = bisect.bisect_right(self.rstarts, addr) - 1
        if j >= 0 and addr <= self.ranges[j][1]:
            return ('sec', self.ranges[j][2], addr - self.ranges[j][0])
        # libogc's start-up turns labels into the MEM1 physical addresses
        # its code runs at before the MMU is on.
        if not physical and addr < 0x80000000:
            w = self.where(addr | 0x80000000, True, tag)
            if w[0] != 'abs':
                return ('phys',) + w
        return ('abs', addr)


D_FORM_BASE = set(range(32, 56)) | {14}
GPR_LOADS = {14, 32, 33, 34, 35, 40, 41, 42, 43, 46}  # addi, integer loads
UPDATE_FORMS = {33, 35, 37, 39, 41, 43, 45, 49, 51, 53, 55}  # rA written


def u16(v):
    return v & 0xffff


def s16(v):
    return (v & 0xffff) - 0x10000 if v & 0x8000 else v & 0xffff


def signed32(v):
    return v - (1 << 32) if v >> 31 else v


def compare_code(a_img, b_img, sa, sb, wa, wb, stats):
    """One .text input section's words in the two links.

    Returns None when they are the same code, else what differs.
    """
    n = len(wa) // 4
    words_a = struct.unpack(f'>{n}I', wa)
    words_b = struct.unpack(f'>{n}I', wb)
    st = _CodeState()

    def pcrel(k):
        # A data word in the code holding a distance from itself:
        # -fPIC's `.long _GLOBAL_OFFSET_TABLE_-.` before a function.
        da, db = signed32(words_a[k]), signed32(words_b[k])
        pa = a_img.where((sa.addr + 4 * k + da) & 0xffffffff)
        pb = b_img.where((sb.addr + 4 * k + db) & 0xffffffff)
        if pa == pb and pa[0] != 'abs':
            stats['pcrel'] += 1
            return True
        return False

    links = (a_img, b_img, sa, sb, stats)
    for k in range(n):
        why = _word(links, st, k, words_a[k], words_b[k])
        if why and not pcrel(k):
            return why
    # A lis whose use is reached by a branch is explained when the same
    # pair of words was explained elsewhere in the section.
    for k in sorted(st.unexplained):
        if (words_a[k], words_b[k]) not in st.explained:
            return (f'+{k * 4:#x}: lis {words_a[k]:08x} / {words_b[k]:08x} '
                    'with no use that explains it')
        stats['pair'] += 1
    return None


class _CodeState:
    """What compare_code knows of the registers as it walks a section."""

    def __init__(self):
        self.hi_a, self.hi_b = {}, {}  # register -> lis value in A, in B
        self.hi_at = {}  # register -> (lis index, its A and B words)
        # register -> the code's own address in A and B (bcl; mflr: -fPIC)
        self.pc = {}
        self.unexplained = set()
        self.explained = set()  # (A, B) words of a lis a use explained

    def forget(self, reg):
        self.hi_a.pop(reg, None)
        self.hi_b.pop(reg, None)


def _branch_target(addr, w, mask, sign):
    disp = w & mask
    disp = disp - (sign << 1) if disp & sign else disp
    return ((0 if w & 2 else addr) + disp) & 0xffffffff


def _word(links, st, k, x, y):
    """One word of a section in the two links.

    Returns None when it is the same instruction (an address in it to the
    same place), else what differs.
    """
    a_img, b_img, sa, sb, stats = links
    at = f'+{k * 4:#x}:'
    op = x >> 26
    if op != y >> 26:
        return f'{at} {x:08x} / {y:08x} (different instructions)'
    if op == 18:  # b, bl, ba
        if (x & ~0x03fffffc) != (y & ~0x03fffffc):
            return f'{at} {x:08x} / {y:08x} (different branches)'
        if x != y or not x & 2:
            ta = _branch_target(sa.addr + 4 * k, x, 0x03fffffc, 0x02000000)
            tb = _branch_target(sb.addr + 4 * k, y, 0x03fffffc, 0x02000000)
            if a_img.where(ta) != b_img.where(tb):
                return (f'{at} branch to {ta:#x} / {tb:#x} '
                        f'({a_img.where(ta)} / {b_img.where(tb)})')
            if x != y:
                stats['branch'] += 1
        return None
    if x == y == 0x429f0005:  # bcl 20,31,.+4: LR is the next address
        st.pc['lr'] = (sa.addr + 4 * k + 4, sb.addr + 4 * k + 4)
        return None
    if (op == 31 and x == y and (x & 0x7ff) == 0x2a6 and
            ((x >> 11) & 0x3ff) == 0x100):  # mflr rD
        if 'lr' in st.pc:
            st.pc[(x >> 21) & 31] = st.pc['lr']
        return None
    if op == 16:  # bc
        st.pc.pop('lr', None)
        if (x & ~0xfffc) != (y & ~0xfffc):
            return f'{at} {x:08x} / {y:08x} (different branches)'
        ta = _branch_target(sa.addr + 4 * k, x, 0xfffc, 0x8000)
        tb = _branch_target(sb.addr + 4 * k, y, 0xfffc, 0x8000)
        if a_img.where(ta) != b_img.where(tb):
            return f'{at} branch to {ta:#x} / {tb:#x}'
        if x != y:
            stats['branch'] += 1
        return None
    rd, ra = (x >> 21) & 31, (x >> 16) & 31
    if op == 15 and ra != 0 and ra in st.pc:
        # addis rD, rA, hi with rA the code's address: a self-relative pair.
        if (x & ~0xffff) != (y & ~0xffff):
            return f'{at} {x:08x} / {y:08x}'
        pa, pb = st.pc[ra]
        st.hi_a[rd] = (pa + (s16(x) << 16)) & 0xffffffff
        st.hi_b[rd] = (pb + (s16(y) << 16)) & 0xffffffff
        st.hi_at[rd] = (k, x, y)
        # Its use is always checked: the code moved, so the same words give
        # another address.
        st.unexplained.add(k)
        st.pc.pop(rd if rd != ra else ra, None)
        return None
    if op == 15 and ra == 0:  # lis rD, hi
        st.pc.pop(rd, None)
        if (x & ~0xffff) != (y & ~0xffff):
            return f'{at} {x:08x} / {y:08x}'
        st.hi_a[rd], st.hi_b[rd] = u16(x) << 16, u16(y) << 16
        st.hi_at[rd] = (k, x, y)
        if x != y:
            st.unexplained.add(k)
        return None
    # ori rA, rS, lo: the base is rS.
    base = ra if op in D_FORM_BASE else (rd if op == 24 else None)
    if base is not None and base != 0 and base in st.hi_a:
        if (x & ~0xffff) != (y & ~0xffff):
            return f'{at} {x:08x} / {y:08x}'
        # Checked where the words differ or the lis before them did. A use
        # of a lis whose register was written since is not seen here.
        if x != y or st.hi_at[base][0] in st.unexplained:
            if op == 24:
                ta, tb = st.hi_a[base] | u16(x), st.hi_b[base] | u16(y)
            else:
                ta = (st.hi_a[base] + s16(x)) & 0xffffffff
                tb = (st.hi_b[base] + s16(y)) & 0xffffffff
            if a_img.where(ta) == b_img.where(tb):
                st.unexplained.discard(st.hi_at[base][0])
                st.explained.add(st.hi_at[base][1:])
                stats['pair'] += 1
            elif x != y:
                return (f'{at} address {ta:#x} / {tb:#x} '
                        f'({a_img.where(ta)} / {b_img.where(tb)})')
        written = ra if op == 24 else (rd if op in GPR_LOADS else None)
        if op in UPDATE_FORMS:
            st.forget(base)
        if written is not None:
            st.forget(written)
        return None
    if x != y:
        return f'{at} {x:08x} / {y:08x}'
    return None


# --- the relocations a link kept (ld --emit-relocs) -----------------------
R_PPC = {
    1: 'ADDR32', 2: 'ADDR24', 3: 'ADDR16', 4: 'ADDR16_LO', 5: 'ADDR16_HI',
    6: 'ADDR16_HA', 7: 'ADDR14', 8: 'ADDR14_BRTAKEN', 9: 'ADDR14_BRNTAKEN',
    10: 'REL24', 11: 'REL14', 12: 'REL14_BRTAKEN', 13: 'REL14_BRNTAKEN',
    18: 'PLTREL24', 23: 'LOCAL24PC', 24: 'UADDR32', 25: 'UADDR16',
    26: 'REL32', 32: 'SDAREL16', 69: 'TPREL16', 70: 'TPREL16_LO',
    71: 'TPREL16_HI', 72: 'TPREL16_HA', 109: 'EMB_SDA21', 249: 'REL16',
    250: 'REL16_LO', 251: 'REL16_HI', 252: 'REL16_HA'
}  # yapf: disable


def _ha(v):
    return ((v + 0x8000) >> 16) & 0xffff


def _abs(t, p):
    del p
    return t


def _rel(t, p):
    return t - p


def _hi(t, p):
    del p
    return t >> 16


def _ha_abs(t, p):
    del p
    return _ha(t)


def _rel_hi(t, p):
    return (t - p) >> 16


def _rel_ha(t, p):
    return _ha(t - p)


_WORD, _HALF, _LI, _BD = 0xffffffff, 0xffff, 0x03fffffc, 0xfffc
# type -> (field bytes at r_offset, its bits, the value from S+A and P).
# The value is None for small-data and thread offsets, which are not
# addresses of the program: the two links must have the same bits there.
FIELDS = {
    1: (4, _WORD, _abs), 24: (4, _WORD, _abs), 26: (4, _WORD, _rel),
    2: (4, _LI, _abs), 10: (4, _LI, _rel), 18: (4, _LI, _rel),
    23: (4, _LI, _rel), 7: (4, _BD, _abs), 8: (4, _BD, _abs),
    9: (4, _BD, _abs), 11: (4, _BD, _rel), 12: (4, _BD, _rel),
    13: (4, _BD, _rel), 3: (2, _HALF, _abs), 25: (2, _HALF, _abs),
    4: (2, _HALF, _abs), 5: (2, _HALF, _hi), 6: (2, _HALF, _ha_abs),
    249: (2, _HALF, _rel), 250: (2, _HALF, _rel), 251: (2, _HALF, _rel_hi),
    252: (2, _HALF, _rel_ha), 32: (2, _HALF, None), 69: (2, _HALF, None),
    70: (2, _HALF, None), 71: (2, _HALF, None), 72: (2, _HALF, None),
    109: (4, 0x001fffff, None),
}  # yapf: disable


def relocations(elf_path):
    """The relocations an executable kept in its allocated sections.

    Returns [(P, type, symbol name, S, A)], P the address patched, or None
    for a link without --emit-relocs.
    """
    # pylint: disable-next=import-outside-toplevel
    from elftools.elf.elffile import ELFFile
    with open(elf_path, 'rb') as stream:
        elf = ELFFile(stream)
        secs = list(elf.iter_sections())
        symtab = elf.get_section_by_name('.symtab')
        syms = [(sym.name, sym['st_value'], sym['st_shndx'])
                for sym in symtab.iter_symbols()]
        rel = []
        found = False
        for s in secs:
            if (s['sh_type'] != 'SHT_RELA' or
                    not secs[s['sh_info']]['sh_flags'] & 0x2):
                continue
            found = True
            for off, info, add in struct.iter_unpack('>IIi', s.data()):
                name, value, shndx = syms[info >> 8]
                if shndx == 'SHN_UNDEF':
                    value = 0  # an undefined weak reference
                rel.append((off, info & 0xff, name, value, add))
    return rel if found else None


class _RelocCheck:
    """compare_relocs' state: the two links and the bytes left to check."""

    def __init__(self, a, b, ra, stats, problems):
        self.a, self.b, self.stats, self.problems = a, b, stats, problems
        self.masked = {}
        for img in (a, b):
            self.masked[id(img)] = {
                name: bytearray(d)
                for name, (_, _, d, _) in img.sections.items()
                if d is not None
            }
        # A switch's jump table, `.long .L6-.L4`, is a REL32 to the case's
        # section plus the entry's offset in the table, so S+A may land past
        # its function. The table's start is an address the code loads
        # (lis/addi): the entry's offset is its distance from the nearest
        # such address before it, the same in both links.
        self.bases = sorted({(v + ad) & 0xffffffff
                             for p, t, _, v, ad in ra
                             if t in (3, 4, 6, 109)})

    def place(self, img, addr):
        w = img.where(addr, tag=False)
        if w[0] == 'sec' and img.sections.get(w[1], (0, 0, None))[2] is None:
            return None  # a section left out
        return w if w[0] in ('in', 'sec') else None

    def index(self, img, rel):
        by = {}
        for p, rtype, sym, value, add in rel:
            pl = self.place(img, p)
            if pl is None:
                continue
            by.setdefault((pl, rtype), []).append((p, sym, value, add))
            if len(by[(pl, rtype)]) > 1:
                self.stats['relocations at one place'] += 1
        return by

    def jump_entry(self, pa, pb, ta, tb):
        a, b = self.a, self.b
        i = bisect.bisect_right(self.bases, pa) - 1
        if (i < 0 or pa != pb or a.where(pa, tag=False)[0] != 'sec' or
                a.sections.get(a.where(pa)[1], (0, 0, 0, 1))[3]):
            return False
        k = pa - self.bases[i]
        if k > 0x10000 or a.where(ta - k, tag=False) != b.where(tb - k,
                                                                tag=False):
            return False
        self.stats['jump-table entries'] += 1
        return True

    def bits_at(self, img, p):
        """(the section's masked bytes, the offset) of the address p."""
        for name, (start, size, d, _) in img.sections.items():
            if d is not None and start <= p < start + size:
                return self.masked[id(img)][name], p - start
        return None, None

    def pair(self, pl, rtype, ea, eb):
        """One relocation in each link at the same place: checked."""
        size, bits, value = FIELDS[rtype]
        rname = R_PPC.get(rtype, rtype)
        (pa, syma, va, aa), (pb, symb, vb, ab) = ea, eb
        ta, tb = (va + aa) & 0xffffffff, (vb + ab) & 0xffffffff
        if (syma == TAG) != (symb == TAG):
            self.problems.append(f'{pl}: {rname} to {syma} / {symb}')
            return False
        where_a = self.a.where(ta, tag=False)
        where_b = self.b.where(tb, tag=False)
        if value is None and rtype in (69, 70, 71, 72):
            # A thread-local's offset in the thread block: the same in both.
            if (syma, ta) != (symb, tb):
                self.problems.append(
                    f'{pl}: {rname} to {syma}+{ta:#x} / {symb}+{tb:#x}')
                return False
        elif (syma != TAG and where_a != where_b and
              not self.jump_entry(pa, pb, ta, tb)):
            self.problems.append(f'{pl}: {rname} to {ta:#x} / {tb:#x} '
                                 f'({where_a} / {where_b})')
            return False
        fmt, full = ('>I', _WORD) if size == 4 else ('>H', _HALF)
        got = []
        for img, p, t in ((self.a, pa, ta), (self.b, pb, tb)):
            d, off = self.bits_at(img, p)
            if d is None or off + size > len(d):
                got.append(None)
                continue
            w = struct.unpack_from(fmt, d, off)[0]
            struct.pack_into(fmt, d, off, w & ~bits & full)
            got.append(w & bits)
            if value is not None:
                want = value(t & 0xffffffff, p) & bits
                if w & bits != want:
                    self.problems.append(
                        f'{pl}: {rname} at {p:#x} holds {w & bits:#x}, its '
                        f'target {t:#x} gives {want:#x} (an address the '
                        'link did not write)')
        if value is None and got[0] != got[1]:
            self.problems.append(f'{pl}: {rname} {got[0]} / {got[1]}')
        self.stats['relocations ' + str(rname)] += 1
        return True


def compare_relocs(a, b, ra, rb, stats, problems):
    """Checks two links by the relocations they kept.

    Relocations pair up by the place they patch (input section and offset).
    Each pair must have one type, one target place, and the bits its target
    gives in each link, so an address the linker left unchanged is caught
    too. Every byte no relocation covers must be the same in both links.
    Returns the relocations checked.
    """
    chk = _RelocCheck(a, b, ra, stats, problems)
    ia, ib = chk.index(a, ra), chk.index(b, rb)
    only = set(ia) ^ set(ib)
    for k in sorted(only, key=str)[:10]:
        side = 'A' if k in ia else 'B'
        problems.append(f'relocation {R_PPC.get(k[1], k[1])} at {k[0]} in '
                        f'{side} only')
    if len(only) > 10:
        problems.append(
            f'... {len(only) - 10} more relocations in one link only')
    checked = 0
    for k in ia.keys() & ib.keys():
        pl, rtype = k
        if rtype not in FIELDS:
            problems.append(
                f'relocation type {rtype} at {pl}: not known to this check')
            continue
        la, lb = ia[k], ib[k]
        if len(la) != len(lb):
            problems.append(f'relocations {R_PPC.get(rtype, rtype)} at '
                            f'{pl}: {len(la)} / {len(lb)}')
            continue
        for ea, eb in zip(la, lb):
            checked += chk.pair(pl, rtype, ea, eb)
    # What no relocation covers: .text input section by input section, the
    # rest section by section.
    ma, mb = chk.masked[id(a)], chk.masked[id(b)]
    by_key_b = {s.key: s for s in b.inputs}
    ta, tb = a.sections['.text'][0], b.sections['.text'][0]
    for s in a.inputs:
        t = by_key_b.get(s.key)
        if (t is None or t.size != s.size or
                not ta <= s.addr < ta + len(ma['.text'])):
            continue
        x = ma['.text'][s.addr - ta:s.addr - ta + s.size]
        y = mb['.text'][t.addr - tb:t.addr - tb + t.size]
        if x != y:
            i = next(i for i in range(len(x)) if x[i] != y[i])
            problems.append(f'{s.name} ({s.member()}) +{i:#x}: bytes no '
                            'relocation explains differ')
    for name in ma.keys() & mb.keys():
        if name == '.text' or ma[name] == mb[name]:
            continue
        x, y = ma[name], mb[name]
        n = min(len(x), len(y))
        i = next((i for i in range(n) if x[i] != y[i]), n)
        problems.append(f'{name}+{i:#x}: bytes no relocation explains differ')
    return checked


def compare(elf_a, map_a, elf_b, map_b, out=sys.stdout, skip=(),
            need_relocs=True):
    """Whether two links of the same objects are the same program.

    skip: sections not compared (a Linux link's .eh_frame, its search table
    and build-id, which the Wii's link discards). Without relocations only
    the words that differ are checked, and need_relocs fails the compare.
    """
    a, b = Image(elf_a, map_a), Image(elf_b, map_b)
    for img in (a, b):
        for name in skip:
            img.sections.pop(name, None)
    ra, rb = relocations(elf_a), relocations(elf_b)
    if ra is None or rb is None:
        print(
            f'compare: no relocations in {elf_a if ra is None else elf_b} '
            '(link with -Wl,--emit-relocs): only the words that differ '
            'between the links are checked, an address left as it was is '
            'not',
            file=out)
        return compare_words(a, b, out) and not need_relocs
    problems, stats = [], Counter()
    if set(a.sections) != set(b.sections):
        problems.append(f'sections: '
                        f'{sorted(set(a.sections) ^ set(b.sections))} in '
                        'one link only')
    for name in a.sections.keys() & b.sections.keys():
        if a.sections[name][1] != b.sections[name][1]:
            problems.append(f'{name}: {a.sections[name][1]} / '
                            f'{b.sections[name][1]} bytes')
        elif name != '.text' and a.sections[name][0] != b.sections[name][0]:
            stats['sections moved'] += 1
    ka, kb = {s.key: s for s in a.inputs}, {s.key: s for s in b.inputs}
    if set(ka) != set(kb):
        diff = sorted(set(ka) ^ set(kb))
        problems.append(f'.text: {len(diff)} input sections in one link '
                        f'only, e.g. {diff[:3]}')
    problems += [p for p in (_gaps(a, 'A'), _gaps(b, 'B')) if p]
    checked = compare_relocs(a, b, ra, rb, stats, problems)
    moved = sum(1 for k, s in ka.items() if k in kb and kb[k].addr != s.addr)
    kinds = ', '.join(f'{k[12:]} {n}' for k, n in sorted(stats.items())
                      if k.startswith('relocations '))
    print(
        f'compare: {len(ka)} input sections of .text '
        f'({sum(s.size for s in a.inputs) / 2**20:.2f} MB), {moved} at '
        f'another address; {checked} relocations, each to the same place in '
        f'both links and each the value its target gives ({kinds}); '
        f"{stats['jump-table entries']} of them jump-table entries; every "
        f"byte no relocation covers the same; {stats['sections moved']} "
        'other sections at another address',
        file=out)
    for p in problems[:40]:
        print('  DIFFERENT: ' + p, file=out)
    verdict = (f'{len(problems)} differences'
               if problems else 'the same program')
    print(f'compare: {verdict} (by the relocations)', file=out)
    return not problems


def _gaps(img, name):
    """.text's words outside the map's input sections that are not padding."""
    start, size, data, _ = img.sections['.text']
    covered = bytearray(size)
    for s in img.inputs:
        if start <= s.addr < start + size:
            covered[s.addr - start:s.addr - start + s.size] = b'\1' * s.size
    gap = sum(1 for i in range(0, size, 4) if not covered[i] and
              data[i:i + 4] not in (b'\0\0\0\0', b'\x60\0\0\0'))
    if not gap:
        return None
    return (f'{name}: .text has {gap} words outside the map\'s sections that '
            'are not padding')


def _compare_text(a, b, problems, stats):
    """compare_words' .text, input section by input section."""
    ia = {s.key: s for s in a.inputs}
    ib = {s.key: s for s in b.inputs}
    if set(ia) != set(ib):
        diff = sorted(set(ia) ^ set(ib))
        problems.append(f'.text: {len(diff)} input sections in one link '
                        f'only, e.g. {diff[:3]}')
    text_a, text_b = a.sections.get('.text'), b.sections.get('.text')
    for key in sorted(set(ia) & set(ib)):
        sa, sb = ia[key], ib[key]
        if sa.size != sb.size:
            problems.append(f'{key}: {sa.size} / {sb.size} bytes')
            continue
        if not (sa.name.startswith('.text') or sa.name == '.init'):
            continue
        ba = text_a[2][sa.addr - text_a[0]:sa.addr - text_a[0] + sa.size]
        bb = text_b[2][sb.addr - text_b[0]:sb.addr - text_b[0] + sb.size]
        stats['code bytes'] += sa.size
        stats['moved'] += sa.addr != sb.addr
        if ba == bb and sa.addr == sb.addr:
            stats['same'] += 1
            continue
        if sa.size % 4:
            if ba != bb:
                problems.append(f'{key}: differs (not whole words)')
            continue
        why = compare_code(a, b, sa, sb, ba, bb, stats)
        if why:
            problems.append(f'{sa.name} ({sa.member()}) {why}')
    return len(ia)


def _data_word(a, b, base_a, base_b, off, words, table):
    """One differing word of a data section: (kind, the table's start).

    kind is 'data' for a pointer to the same place, 'table' for a jump
    table entry, 'pcrel' for a distance from the word itself, None for a
    word that is none of these.
    """
    va, vb = words
    wa, wb = a.where(va), b.where(vb)
    if wa[0] != 'abs' and wa == wb:
        return 'data', None
    # A jump table, `.long .L6-.L4`: the case's code less the table's
    # address. The table starts at the run's first word, or here.
    for start in ([table] if table is not None else []) + [off]:
        ta = a.where((base_a + start + va) & 0xffffffff)
        tb = b.where((base_a + start + vb) & 0xffffffff)
        if ta == tb and ta[0] == 'in':
            return 'table', start
    # .eh_frame's pc-relative starts, where a link keeps them.
    ra = a.where((base_a + off + va) & 0xffffffff)
    rb = b.where((base_b + off + vb) & 0xffffffff)
    if ra == rb and ra[0] == 'in':
        return 'pcrel', None
    return None, table


def _compare_data(a, b, name, problems, stats):
    """compare_words' check of one section other than .text."""
    (aa, an, ad, aexec), (ba, bn, bd, _) = a.sections[name], b.sections[name]
    if an != bn:
        problems.append(f'{name}: {an} / {bn} bytes')
        return
    if aa != ba:
        stats['sections moved'] += 1
    if ad is None or ad == bd:
        return
    if aexec:
        # Code outside .text, the start-up's .init: one section.
        if an % 4 or aa != ba:
            problems.append(f'{name}: code outside .text differs')
            return
        why = compare_code(a, b, Sec(name, aa, an, name),
                           Sec(name, ba, bn, name), ad, bd, stats)
        if why:
            problems.append(f'{name} {why}')
        return
    table = None  # where a run of differing words, a jump table, starts
    for off in range(0, an - an % 4, 4):
        x, y = ad[off:off + 4], bd[off:off + 4]
        if x == y:
            table = None
            continue
        words = struct.unpack('>I', x)[0], struct.unpack('>I', y)[0]
        kind, table = _data_word(a, b, aa, ba, off, words, table)
        if kind:
            stats[kind] += 1
            continue
        problems.append(f'{name}+{off:#x}: {words[0]:08x} / {words[1]:08x} '
                        f'({a.where(words[0])} / {b.where(words[1])})')
        if len(problems) > 50:
            break
    if an % 4 and ad[an - an % 4:] != bd[an - an % 4:]:
        problems.append(f'{name}: its last bytes differ')


def compare_words(a, b, out):
    """The compare without relocations.

    Only the words that differ between the two links are checked, each to be
    an address of the same place in both. A word the linker should have
    changed and did not is not seen.
    """
    problems = []
    stats = Counter()
    if set(a.sections) != set(b.sections):
        problems.append(f'sections: '
                        f'{sorted(set(a.sections) ^ set(b.sections))} in '
                        'one link only')
    n = _compare_text(a, b, problems, stats)
    problems += [p for p in (_gaps(a, 'A'), _gaps(b, 'B')) if p]
    for name in sorted(set(a.sections) & set(b.sections)):
        if name != '.text':
            _compare_data(a, b, name, problems, stats)
    print(
        f'compare: {n} input sections of .text '
        f"({stats['code bytes'] / 2**20:.2f} MB), {stats['moved']} at "
        f"another address; {stats['same']} the same bytes at the same "
        f"address; {stats['branch']} branches, {stats['pair']} address "
        f"pairs and {stats['pcrel']} self-relative words that differ, each "
        f"to the same place; {stats['data']} data words (pointers) and "
        f"{stats['table']} jump-table entries that differ, each to the same "
        f"place; {stats['sections moved']} other sections at another "
        'address',
        file=out)
    for p in problems[:40]:
        print('  DIFFERENT: ' + p, file=out)
    verdict = (f'{len(problems)} differences'
               if problems else 'the same program')
    print(f'compare: {verdict}', file=out)
    return not problems


# --- what the order should do to the caches -------------------------------
# A static estimate, not a measurement. Broadway: L1I 32 KB, 8 ways, 32-byte
# lines; L2 (code and data) 256 KB, 2 ways, 64-byte lines.
CACHES = (('L1I', 32 << 10, 8, 32), ('L2', 256 << 10, 2, 64))


def fit(funcs, selfc, elf):
    """The share of samples in lines past their set's ways, for each cache.

    The sampled functions are placed where elf has them, and a set's
    lightest lines past its ways count. A sample's weight is spread evenly
    over its function's lines. Also returns the bytes from the first to the
    last sampled function.
    """
    target = defaultdict(list)
    for start, size, name, file in elf_functions(elf):
        target[name].append((start, size, file))
    weight = Counter()
    total = sum(selfc.values())
    lo, hi = 1 << 32, 0
    for i, n in selfc.items():
        _, _, name, file = funcs[i]
        cands = target.get(name, [])
        if len(cands) > 1 and file:
            cands = [c for c in cands if c[2] == file] or cands
        if not cands:
            continue
        start, size, _ = cands[0]
        size = max(size, 4)
        lo, hi = min(lo, start), max(hi, start + size)
        for cache, _, _, line in CACHES:
            first, last = start // line, (start + size - 1) // line
            for ln in range(first, last + 1):
                weight[(cache, ln)] += n / (last - first + 1)
    out = {}
    for cache, cap, ways, line in CACHES:
        sets = cap // (ways * line)
        by_set = defaultdict(list)
        for (c, ln), w in weight.items():
            if c == cache:
                by_set[ln % sets].append(w)
        over = sum(
            sum(sorted(ws, reverse=True)[ways:]) for ws in by_set.values())
        out[cache] = over / max(1, total)
    return out, hi - lo


# --- the command line -----------------------------------------------------
def order_cmd(a):
    funcs, selfc, edges, _, used, prof = profile_counts(
        a.elf, a.log, a.start, a.secs, a.profile)
    secs = parse_map(a.map)
    order, by_key, by_name, gself, missing, nfirst = make_order(
        funcs, selfc, edges, secs)
    total = sum(selfc.values())

    def size(g):
        return sum(by_key[k].size for k in g)

    acc = cnt = 0
    marks = [32 << 10, 128 << 10, 256 << 10, 512 << 10]
    dens = []
    for g in order[:nfirst]:
        acc += size(g)
        cnt += gself[g]
        while marks and acc >= marks[0]:
            dens.append(
                f'{marks.pop(0) >> 10} KB {100 * cnt / max(1, total):.1f}%')
    first_kb = sum(size(g) for g in order[:nfirst]) / 1024
    all_kb = sum(size(g) for g in order) / 1024
    share = 100 * sum(gself.values()) / max(1, total)
    name = a.name or Path(a.log).resolve().parent.name
    span = f' for {a.secs:g} s' if a.secs else ''
    header = [
        f"tools/wii_layout.py order: the run {name}'s profile "
        f"({prof.note or 'no note'}), {used} samples from {a.start:g} s"
        f'{span}',
        f'{nfirst} sections with samples of their own ({first_kb:.0f} KB, '
        f'{share:.1f}% of the samples), densest first; then '
        f'{len(order) - nfirst} seen only on the stacks, by a walk up the '
        f'call graph ({all_kb:.0f} KB in all)',
        'the samples the densest hold: ' + ', '.join(dens),
        'for build_wii.py host --layout (XI_WII_LAYOUT)'
    ]
    lines = write_order(a.out, order, by_key, by_name, header)
    for h in header:
        print(h)
    names = ''
    if missing:
        names = ': ' + ', '.join(n for _, n in sorted(missing)[::-1][:8])
    print(f'{a.out}: {len(lines)} lines; {len(missing)} sampled functions '
          f'not in this build ({sum(n for n, _ in missing)} samples)' + names)
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(
        description=__doc__.splitlines()[0], epilog=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    o = sub.add_parser('order')
    o.add_argument('elf', help='the ELF of the run that wrote the profile')
    o.add_argument('log', help='the console log with the WLPROF/WLPS lines')
    o.add_argument('--map', required=True,
                   help='the link map of the build the order is for')
    o.add_argument('--from', dest='start', type=float, default=0.0,
                   help='seconds into the profile (0)')
    o.add_argument('--secs', type=float, default=0.0,
                   help='seconds of it (0: to its end)')
    o.add_argument('--profile', type=int, default=-1,
                   help="which of the log's profiles (the last)")
    o.add_argument('--name',
                   help="the run, for the header (default: the log's folder)")
    o.add_argument('-o', '--out', default='platforms/wii/layout/crowd.ld')
    p = sub.add_parser('placed')
    p.add_argument('order')
    p.add_argument('map')
    f = sub.add_parser('fit')
    f.add_argument('elf', help='the ELF of the run that wrote the profile')
    f.add_argument('log')
    f.add_argument('targets', nargs='+',
                   help='the ELFs to place the sampled functions by')
    f.add_argument('--from', dest='start', type=float, default=0.0)
    f.add_argument('--secs', type=float, default=0.0)
    f.add_argument('--profile', type=int, default=-1)
    c = sub.add_parser('compare')
    c.add_argument('elf_a')
    c.add_argument('map_a')
    c.add_argument('elf_b')
    c.add_argument('map_b')
    a = ap.parse_args(argv)
    if a.cmd == 'order':
        return order_cmd(a)
    if a.cmd == 'placed':
        n, found, want, lead, lead_bytes, start = placed(a.order, a.map)
        print(f'layout: {lead} of the {want} sections the order names (its '
              f'{found} of {n} lines this build has) first in .text, in its '
              f'order ({lead_bytes / 1024:.0f} KB from {start:#x})')
        return 0 if lead == want else 1
    if a.cmd == 'fit':
        funcs, selfc, _, _, _, _ = profile_counts(a.elf, a.log, a.start,
                                                  a.secs, a.profile)
        for t in a.targets:
            shares, span = fit(funcs, selfc, t)
            print(f'{t}: the sampled functions over {span / 2**20:.2f} MB; '
                  "samples in lines past their set's ways: " +
                  ', '.join(f'{c} {100 * v:.1f}%' for c, v in shares.items()))
        return 0
    return 0 if compare(a.elf_a, a.map_a, a.elf_b, a.map_b) else 1


def tag_value(order_path):
    """The value a layout build gives xi_wii_layout: the order file's hash.

    Never 0, and below 0x80000000 so it is not an address of the program.
    """
    h = int.from_bytes(
        hashlib.sha256(Path(order_path).read_bytes()).digest()[:4], 'big')
    return (h & 0x7ffffffe) | 1


if __name__ == '__main__':
    sys.exit(main())
