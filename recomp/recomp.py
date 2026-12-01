"""FFXiMain recompiler driver.

  python recomp/recomp.py --meta <meta.json> --image <unpacked.dll> --out generated/ \
      [--functions 0x10317480,0x10312980,...] [--all] [--stats] [--hooks name=0x100863d6,...]
      [--wraps name=0x10080dc0,...] [--patches <patches.json>]

Options:
  --functions  Translate those entries and everything they reach by direct
               call or tail jump. A differential test needs this closure.
  --all        Translate every function in the metadata.
  --stats      Also print a coverage report of unimplemented instructions.
  --hooks      Instructions where the host may step in (builds.json
               "hooks"). Before each one, the translation stores the guest's
               registers, calls rt_hook_<name> (a GuestFn in table.c, NULL
               until the host sets it), and reloads them.
  --wraps      Functions the host may replace (builds.json "wraps").
               f_XXXXXXXX's translation becomes f_XXXXXXXX_body. f_XXXXXXXX
               calls rt_wrap_<name> instead when the host sets it. The wrap
               runs at the function's entry (esp at the return address) and
               either calls rt_orig_<name> (the body) or returns for it
               (runtime.h rt_return). Direct calls, tail jumps and rt_table
               (indirect calls, vtables) all reach the wrap.
  --patches    Code patches addons write over the game's code (builds.json
               "patches", {"group": {"0xADDR": "hexbytes", ...}, ...}). The
               recompiled C would never run those bytes otherwise. Each
               function a group touches is translated again with the bytes
               in place, as f_XXXXXXXX_p_<group>. It runs instead of the
               original while the host sets rt_patch_<group>, which
               host/addons/patch.c does while the bytes are in guest memory.
               table.c lists the patches (rt_patches) for the host to check.

Output: funcs.h (prototypes), funcs_NNN.c (translations) and table.c (the
address-to-function table for indirect calls). builds.json is
recomp/meta/builds.json.
"""
import argparse
import collections
import json
import os
import sys

import capstone
import pefile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from x86c import FunctionTranslator  # noqa: E402
import wii_prepass  # noqa: E402  pylint: disable=wrong-import-position

# The MSVC CRT's _setjmp3, up to where it stores the return address:
# mov edx,[esp+4], then ebp, ebx, edi, esi, esp and [esp] into the jmp_buf.
# It is found by its bytes, so the metadata needs no address for it.
# FFXiMain 2026-09-03 has it at 0x103161e4, 2026-10-05 at 0x10316224 and
# 2026-11-02 at 0x10317824. Each call to it is followed by the host's setjmp
# (x86c.py call, runtime.c), which is where the CRT's longjmp lands.
SETJMP3 = bytes.fromhex('8b542404' '892a' '895a04' '897a08' '89720c' '896210' '8b0424' '894214')


class Program:
    def __init__(self, meta, image_path):
        self.meta = meta
        # Translated names: f_XXXXXXXX for FFXiMain, <module>_XXXXXXXX else.
        self.prefix = 'f_'
        pe = pefile.PE(image_path, fast_load=True)
        self.base = pe.OPTIONAL_HEADER.ImageBase
        if self.base != meta['image_base']:
            raise SystemExit('image base %#x does not match metadata %#x' % (self.base, meta['image_base']))
        self.image = pe.get_memory_mapped_image()
        self.md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
        self.md.detail = True
        self.functions = {f['entry']: f['ranges'] for f in meta['functions']}
        self.entries = set(self.functions)
        self.switches = {s['at']: s['targets'] for s in meta['switches'] if s['targets']}
        self.referenced = set()
        self.hooks = {}  # address -> name (--hooks)
        self.hooked = set()
        self.wraps = {}  # function entry -> name (--wraps)
        self.patches = {}  # group -> {address: bytes} (--patches)
        self.overlay = None  # while translating a patched variant: {address: byte}
        self.relocs = self.text_relocations(pe)
        self.inner = self.add_data_entries(pe)
        self.inner |= self.add_branch_entries()
        self.setjmp = {e for e in self.entries if self.read(e, len(SETJMP3)) == SETJMP3}
        self.setjmp_sites = []  # the return address of every call to _setjmp3 translated
        wii_prepass.setup(self, pe)  # XI_TRANSLATE_WII's cuts (wii_cuts.py)

    def add_data_entries(self, pe):
        """Adds entries for code that the image's data points at.

        Vtables, callbacks and exception handlers are called indirectly, so
        each address must be an entry. The metadata misses some:
          * Ghidra folds a small function into the one that tail-jumps to
            it. FFXiMain 2026-09-03: 0x100542e0, slot 0 of the vtable at
            0x1032b69c, sits in a range of 0x10054460. It becomes an entry
            with its host's ranges, so branches back into the host stay
            inside the translation.
          * Ghidra leaves a few out (0x1019d090). One outside every range
            becomes an entry if it decodes as code up to a ret.

        Returns:
            The entries inside another function's body. The Windows loader
            must not put a 5-byte jmp there.
        """
        import bisect
        import struct
        pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY['IMAGE_DIRECTORY_ENTRY_BASERELOC']])
        text_lo, text_hi = self.meta['text']
        spans = sorted((lo, hi, entry) for entry, ranges in self.functions.items() for lo, hi in ranges)
        starts = [lo for lo, _, _ in spans]
        inner = set()
        for block in getattr(pe, 'DIRECTORY_ENTRY_BASERELOC', ()):
            for e in block.entries:
                if e.type != 3:  # IMAGE_REL_BASED_HIGHLOW
                    continue
                target = struct.unpack_from('<I', self.image, e.rva)[0]
                if not text_lo <= target < text_hi or target in self.functions:
                    continue
                i = bisect.bisect_right(starts, target) - 1
                if i >= 0 and spans[i][0] <= target < spans[i][1]:
                    if not self.on_boundary(spans[i][2], target):
                        continue  # inside one of the host's instructions: a table in .text, not code
                    self.functions[target] = [list(r) for r in self.functions[spans[i][2]]]
                    inner.add(target)
                else:
                    end = self.code_until_ret(target)
                    if end:
                        self.functions[target] = [[target, end]]
        self.add_code_pointer_entries(spans, starts)
        self.entries = set(self.functions)
        return inner

    def add_code_pointer_entries(self, spans, starts):
        """Adds entries for functions whose address code uses as an immediate.

        Examples are a callback stored in a struct or an exception handler
        pushed, when the function is outside every range. FFXiMain
        2026-09-03: 0x100a30b4 stores 0x100a3130, called through
        [esi+0x54] when the settings menu opens. These addresses are in
        .text's own relocations. Only immediates count. An address used as
        a displacement is a table read (switch tables, byte maps), and
        tables decode as code.
        """
        import bisect
        import struct
        text_lo, text_hi = self.meta['text']
        tables = {s['table'] for s in self.meta['switches']}
        md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
        md.detail = True

        def span_of(a):
            i = bisect.bisect_right(starts, a) - 1
            return spans[i] if i >= 0 and spans[i][0] <= a < spans[i][1] else None

        decoded = {}
        for site in sorted(self.relocs):
            host = span_of(site)
            if not host:
                continue  # a table in a gap, not an instruction
            target = struct.unpack_from('<I', self.image, site - self.base)[0]
            if not text_lo <= target < text_hi or target in self.functions or target in tables or span_of(target):
                continue
            entry = host[2]
            if entry not in decoded:
                ins = sorted((i for lo, hi in self.functions[entry] for i in md.disasm(self.read(lo, hi - lo), lo)),
                             key=lambda i: i.address)
                decoded[entry] = ([i.address for i in ins], ins)
            addrs, ins = decoded[entry]
            k = bisect.bisect_right(addrs, site) - 1
            if k < 0:
                continue
            i = ins[k]
            if not i.imm_offset or i.address + i.imm_offset != site:
                continue  # a displacement: data
            end = self.code_until_ret(target)
            if end:
                self.functions[target] = [[target, end]]

    def add_branch_entries(self):
        """Adds entries for direct branches that land outside an entry.

        This covers a call to an address that is not an entry, or a jump
        into another function's body. FFXiMain 2026-09-03: 0x101f320f calls
        0x101f0260, inside a range of 0x1007ad70. A target on one of the
        host's instruction boundaries becomes an entry, so the branch is a
        call or tail call into its own translation. A target inside an
        instruction is data decoded as code and is skipped (0x10069500
        "jumps" into a call's operand).

        Returns:
            The entries inside another function's body.
        """
        import bisect
        md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)  # no detail: fast
        text_lo, text_hi = self.meta['text']
        spans = sorted((lo, hi, entry) for entry, ranges in self.functions.items() for lo, hi in ranges)
        starts = [lo for lo, _, _ in spans]

        def span_of(a):
            i = bisect.bisect_right(starts, a) - 1
            return spans[i] if i >= 0 and spans[i][0] <= a < spans[i][1] else None

        targets = {}
        for entry, ranges in list(self.functions.items()):
            own = [(lo, hi) for lo, hi in ranges]
            for lo, hi in ranges:
                for addr, size, mn, op in md.disasm_lite(self.read(lo, hi - lo), lo):
                    if mn != 'call' and not mn.startswith('j') and mn not in ('loop', 'loope', 'loopne'):
                        continue
                    if not op.startswith('0x'):
                        continue
                    t = int(op, 16)
                    if t in self.functions or not text_lo <= t < text_hi:
                        continue
                    if mn == 'call' or not any(a <= t < b for a, b in own):
                        targets.setdefault(t, mn == 'call')
        inner = set()
        for t, is_call in sorted(targets.items()):
            s = span_of(t)
            if s and s[2] != t and not self.on_boundary(s[2], t):
                continue  # inside one of the host's instructions: the branch is data decoded as code
            if s and s[2] != t:
                self.functions[t] = [list(r) for r in self.functions[s[2]]]
                inner.add(t)
            elif not s and is_call:
                end = self.code_until_ret(t)
                if end:
                    self.functions[t] = [[t, end]]
        self.entries = set(self.functions)
        return inner

    def on_boundary(self, host, a):
        """Whether a starts an instruction of host's ranges, decoded linearly."""
        if not hasattr(self, '_boundaries'):
            self._boundaries = {}
            self._md_lite = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
        if host not in self._boundaries:
            self._boundaries[host] = {i[0] for lo, hi in self.functions[host]
                                      for i in self._md_lite.disasm_lite(self.read(lo, hi - lo), lo)}
        return a in self._boundaries[host]

    def code_until_ret(self, va, limit=0x1000):
        """Returns the end of straight-line code from va to its first ret.

        Returns 0 if it does not look like code: it runs out, or uses ports
        (data tables inside .text decode as in/ins).
        """
        for ins in self.md.disasm(self.read(va, limit), va):
            if ins.mnemonic in ('in', 'out', 'insb', 'insd', 'outsb', 'outsd', 'hlt', 'cli', 'sti'):
                return 0
            if ins.mnemonic.startswith('ret'):
                return ins.address + ins.size
        return 0

    def text_relocations(self, pe):
        """Every location in .text that holds an absolute image address.

        The PE relocation directory covers only .rdata and .data. The
        packer's stub applies these itself, from a private table at the
        start of .reloc. It uses the normal base-relocation block format and
        ends at the first block past .text or of size 0.
        """
        import struct
        reloc = next(s for s in pe.sections if s.Name.rstrip(b'\0') == b'.reloc')
        text = next(s for s in pe.sections if s.Name.rstrip(b'\0') == b'.text')
        text_end = text.VirtualAddress + text.Misc_VirtualSize
        off = reloc.VirtualAddress
        out = set()
        while True:
            page, size = struct.unpack_from('<II', self.image, off)
            if size == 0 or page >= text_end:
                break
            for k in range((size - 8) // 2):
                e = struct.unpack_from('<H', self.image, off + 8 + 2 * k)[0]
                if e >> 12 == 3:  # IMAGE_REL_BASED_HIGHLOW
                    out.add(self.base + page + (e & 0xFFF))
            off += size
        return out

    def read(self, va, n):
        off = va - self.base
        b = self.image[off:off + n]
        if self.overlay:
            b = bytearray(b)
            for a, v in self.overlay.items():
                if va <= a < va + n:
                    b[a - va] = v
            b = bytes(b)
        return b

    def function_of(self, a):
        """The entry of the function whose ranges hold address a (None if none does)."""
        for e, ranges in self.functions.items():
            for lo, hi in ranges:
                if lo <= a < hi:
                    return e
        return None


def write_if_changed(path, text):
    """Writes path only if it changed, so incremental builds stay small."""
    try:
        with open(path) as f:
            if f.read() == text:
                return
    except OSError:
        pass
    with open(path, 'w') as f:
        f.write(text)


def patch_kinds(prog, entries):
    """Returns 0 per entry if a 5-byte jmp fits there safely, else 1.

    Safe means it touches no other entry and no live bytes.
    """
    all_entries = sorted(prog.entries)
    nxt = {a: b for a, b in zip(all_entries, all_entries[1:])}
    kinds = []
    for e in entries:
        ok = e not in prog.inner and nxt.get(e, e + 5) - e >= 5
        if ok:
            end = max(hi for lo, hi in prog.functions[e] if lo <= e < hi) if any(lo <= e < hi for lo, hi in prog.functions[e]) else e
            if end < e + 5:
                tail = prog.read(end, e + 5 - end)
                ok = all(b in (0xCC, 0x90) for b in tail)
        kinds.append(0 if ok else 1)
    return kinds


def retail_dll():
    import winreg
    for view in (winreg.KEY_WOW64_32KEY, winreg.KEY_WOW64_64KEY):
        try:
            k = winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r'SOFTWARE\PlayOnlineUS\InstallFolder', 0, winreg.KEY_READ | view)
            return os.path.join(winreg.QueryValueEx(k, '0001')[0], 'FFXiMain.dll')
        except OSError:
            continue
    raise SystemExit('FINAL FANTASY XI install not found in the registry; pass --retail')


def image_constants(prog, image_path):
    """Returns what the loader needs to rebuild and verify .text."""
    sys.path.insert(0, os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'tools')))
    import unpack  # the static unpacker (tools/unpack.py)
    pe = pefile.PE(image_path, fast_load=True)
    text = next(s for s in pe.sections if s.Name.rstrip(b'\0') == b'.text')
    packed = unpack.packed_section(pe)
    src_len, dst_len, oep = unpack.parse_stub(pe)
    reloc = next(s for s in pe.sections if s.Name.rstrip(b'\0') == b'.reloc')
    return {
        'base': prog.base,
        'reloc_rva': reloc.VirtualAddress,
        'timestamp': pe.FILE_HEADER.TimeDateStamp,
        'size': pe.OPTIONAL_HEADER.SizeOfImage,
        'text_rva': text.VirtualAddress,
        'text_size': dst_len,
        'packed_rva': packed.VirtualAddress,
        'packed_len': src_len,
        'oep': prog.base + oep,
    }


def gate(prog, e, lines, variants):
    """Emits the entry glue for --wraps and --patches.

    The translation is renamed <fn>_body and each patched variant
    <fn>_p_<group>. <fn>_sel picks a variant whose patch is in place, else
    the body. <fn> calls the host's wrap if set, else <fn>_sel.
    """
    fn = '%s%08x' % (prog.prefix, e)
    head = 'void %s(Guest* g)' % fn
    if lines[0] != head:
        raise SystemExit('--wraps/--patches: unexpected translation header for %#x' % e)
    out = ['void %s_body(Guest* g)' % fn] + lines[1:]
    inner = fn + '_body'
    if variants:
        for group, v in variants:
            if v[0] != head:
                raise SystemExit('--patches: unexpected translation header for %#x' % e)
            out += ['', '/* recomp.py --patches %s: this function with the patch in place */' % group,
                    'void %s_p_%s(Guest* g)' % (fn, group)] + v[1:]
        out += ['', 'void %s_sel(Guest* g)' % fn, '{']
        for group, _ in variants:
            out.append('    if (rt_patch_%s) { %s_p_%s(g); return; }' % (group, fn, group))
        out += ['    %s_body(g);' % fn, '}']
        inner = fn + '_sel'
    out.append('')
    if e in prog.wraps:
        name = prog.wraps[e]
        out += ['/* recomp.py --wraps %s: the host may replace this function */' % name, head, '{',
                '    if (rt_wrap_%s) rt_wrap_%s(g);' % (name, name), '    else %s(g);' % inner, '}']
    else:
        out += [head, '{', '    %s(g);' % inner, '}']
    return out


def report_setjmp(prog):
    """Reports _setjmp3 and its call sites (x86c.py call).

    Refuses a resume address that is also an entry. rt_lookup_any would
    find it before runtime.c's longjmp records and run it as a call.
    """
    if not prog.setjmp:
        return
    sites = sorted(set(prog.setjmp_sites))
    print('setjmp: _setjmp3 at %s, %d call(s) resumed by the host\'s longjmp'
          % (', '.join('%#x' % e for e in sorted(prog.setjmp)), len(sites)))
    clash = [a for a in sites if a in prog.entries]
    if clash:
        raise SystemExit('setjmp: resume address(es) %s are also function entries'
                         % ', '.join('%#x' % a for a in clash))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--meta', required=True)
    ap.add_argument('--image', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('--functions', default='')
    ap.add_argument('--all', action='store_true')
    ap.add_argument('--stats', action='store_true')
    ap.add_argument('--chunk', type=int, default=400)
    ap.add_argument('--retail', help='the retail (packed) DLL; default: FFXiMain.dll from the registry')
    ap.add_argument('--hooks', default='', help='name=0xADDR,...: host hook points (see above)')
    ap.add_argument('--wraps', default='', help='name=0xADDR,...: functions the host may replace (see above)')
    ap.add_argument('--patches', default='', help='a JSON file of addon code patches (see above)')
    ap.add_argument('--module', default='',
                    help='a second module (e.g. ffxi for FFXi.dll): functions are named <module>_XXXXXXXX, the '
                         'module has its own relocation delta, and table.c defines RtModule rt_module_<module> '
                         'instead of the rt_table/rt_image_* globals FFXiMain uses')
    args = ap.parse_args()

    meta = json.load(open(args.meta))
    prog = Program(meta, args.image)
    prog.prefix = args.module + '_' if args.module else 'f_'
    for h in filter(None, args.hooks.split(',')):
        name, addr = h.split('=')
        prog.hooks[int(addr, 16)] = name
    for w in filter(None, args.wraps.split(',')):
        name, addr = w.split('=')
        a = int(addr, 16)
        if a not in prog.entries:
            raise SystemExit('--wraps: %s=%#x is not a function entry in the metadata' % (name, a))
        prog.wraps[a] = name
    patched = {}  # function entry -> [groups that patch it]
    if args.patches:
        with open(args.patches) as f:
            for group, spots in json.load(f).items():
                if not group.replace('_', '').isalnum():
                    raise SystemExit('--patches: %r is not a C identifier' % group)
                prog.patches[group] = {}
                for addr, hexbytes in spots.items():
                    a = int(addr, 16)
                    data = bytes.fromhex(hexbytes)
                    for i, v in enumerate(data):
                        prog.patches[group][a + i] = v
                    e = prog.function_of(a)
                    if e is None:
                        raise SystemExit('--patches: %s at %#x is in no function' % (group, a))
                    if group not in patched.setdefault(e, []):
                        patched[e].append(group)

    if args.all:
        todo = sorted(prog.entries)
        closure = False
    else:
        todo = [int(x, 16) for x in args.functions.split(',') if x]
        closure = True
        for e in todo:
            if e not in prog.entries:
                raise SystemExit('%#x is not a function entry in the metadata' % e)

    if prog.wii:
        wii_prepass.run(prog, patched, args.module)

    done = {}
    unimpl = collections.Counter()
    unimpl_funcs = set()
    queue = list(todo)
    while queue:
        e = queue.pop()
        if e in done:
            continue
        prog.referenced = set()
        t = FunctionTranslator(prog, e, prog.functions[e])
        done[e] = t.translate()
        variants = []
        for group in patched.get(e, []):
            prog.overlay = prog.patches[group]
            v = FunctionTranslator(prog, e, prog.functions[e]).translate()
            prog.overlay = None
            variants.append((group, v))
        if e in prog.wraps or variants:
            done[e] = gate(prog, e, done[e], variants)
        for addr, mn, why in t.unimpl:
            unimpl[why if why.startswith('x87') else mn] += 1
            unimpl_funcs.add(e)
        if closure:
            queue.extend(r for r in prog.referenced if r not in done)

    wii_prepass.report(prog, done)
    os.makedirs(args.out, exist_ok=True)
    entries = sorted(done)
    # A second module relocates apart from FFXiMain, so it reads its own
    # delta.
    delta = ('\n#undef RD\n#define RD rt_delta_%s\nextern uint32_t rt_delta_%s;\n' % (args.module, args.module)
             if args.module else '')
    # Every translated file includes funcs.h. Rewriting it unchanged would
    # make every object out of date.
    h = ['/* generated by recomp.py - do not edit, do not commit */\n#pragma once\n#include "guest.h"\n%s\n' % delta]
    for e in entries:
        h.append('void %s%08x(Guest* g);\n' % (prog.prefix, e))
    for name in sorted(prog.hooks.values()):
        h.append('extern GuestFn rt_hook_%s;\n' % name)
    for e, name in sorted(prog.wraps.items()):
        h.append('void %s%08x_body(Guest* g);\nextern GuestFn rt_wrap_%s;\nextern const GuestFn rt_orig_%s;\n'
                 % (prog.prefix, e, name, name))
    for e, groups in sorted(patched.items()):
        h.append('void %s%08x_sel(Guest* g);\n' % (prog.prefix, e))
        if e not in prog.wraps:
            h.append('void %s%08x_body(Guest* g);\n' % (prog.prefix, e))
        for group in groups:
            h.append('void %s%08x_p_%s(Guest* g);\n' % (prog.prefix, e, group))
    for group in sorted(prog.patches):
        h.append('extern volatile int rt_patch_%s;\n' % group)
    write_if_changed(os.path.join(args.out, 'funcs.h'), ''.join(h))
    chunks = set()
    for k in range(0, len(entries), args.chunk):
        name = 'funcs_%03d.c' % (k // args.chunk)
        chunks.add(name)
        text = ('/* generated by recomp.py - do not edit, do not commit */\n#include "funcs.h"\n\n'
                '#if defined(_MSC_VER)\n#pragma warning(disable: 4102 4189 4101 4702)\n'
                '#pragma code_seg(".xlat") /* translated code in its own section: the profiler tells it from the runtime */\n'
                '#endif\n\n')
        text += ''.join('\n'.join(done[e]) + '\n\n' for e in entries[k:k + args.chunk])
        write_if_changed(os.path.join(args.out, name), text)
    for old in os.listdir(args.out):
        if old.startswith('funcs_') and old.endswith('.c') and old not in chunks:
            os.remove(os.path.join(args.out, old))
    missed = sorted(set(prog.hooks) - prog.hooked)
    if missed and args.all:
        raise SystemExit('--hooks: %s is not an instruction in any translated function'
                         % ', '.join('%s=%#x' % (prog.hooks[a], a) for a in missed))
    kinds = patch_kinds(prog, entries)
    img = image_constants(prog, args.retail or retail_dll())
    with open(os.path.join(args.out, 'table.c'), 'w') as f:
        f.write('/* generated by recomp.py - do not edit, do not commit */\n#include "runtime.h"\n#include "funcs.h"\n\n')
        if args.module:
            # A second module gets one descriptor, which the runtime
            # registers with rt_add_module, and its delta.
            m = args.module
            f.write('uint32_t rt_delta_%s;\n\nstatic const RtEntry table[] = {\n' % m)
            for e in entries:
                f.write('    { 0x%08Xu, %s%08x },\n' % (e, prog.prefix, e))
            f.write('};\n\n/* The pinned retail build this translation belongs to. */\n')
            f.write('const RtModule rt_module_%s = {\n    "%s", table, %d, &rt_delta_%s,\n' % (m, m, len(entries), m))
            f.write('    ' + ', '.join('0x%Xu' % img[k] for k in ('base', 'timestamp', 'size', 'text_rva', 'text_size',
                                                                     'packed_rva', 'packed_len', 'oep', 'reloc_rva')))
            f.write(',\n};\n')
            print('module %s: translated %d functions (%d with unimplemented instructions)' % (m, len(entries), len(unimpl_funcs)))
            report_setjmp(prog)
            if args.stats or unimpl:
                for k, v in unimpl.most_common(40):
                    print('  %7d  %s' % (v, k))
            return
        for name in sorted(prog.hooks.values()):
            f.write('GuestFn rt_hook_%s; /* recomp.py --hooks */\n' % name)
        for e, name in sorted(prog.wraps.items()):
            orig = 'f_%08x_sel' % e if e in patched else 'f_%08x_body' % e
            if e not in done:
                orig = '0'  # outside a --functions slice: nothing to point at
            f.write('GuestFn rt_wrap_%s; /* recomp.py --wraps */\nconst GuestFn rt_orig_%s = %s;\n' % (name, name, orig))
        for group in sorted(prog.patches):
            f.write('volatile int rt_patch_%s; /* recomp.py --patches */\n' % group)
        # One entry per run of patched bytes, for the host to compare with
        # memory.
        f.write('static const unsigned char rt_patch_bytes[] = {')
        patch_runs, off = [], 0
        blob = []
        for group in sorted(prog.patches):
            spots = sorted(prog.patches[group].items())
            k = 0
            while k < len(spots):
                start, run = spots[k][0], [spots[k][1]]
                while k + 1 < len(spots) and spots[k + 1][0] == spots[k][0] + 1:
                    k += 1
                    run.append(spots[k][1])
                patch_runs.append((group, start, off, len(run)))
                blob += run
                off += len(run)
                k += 1
        f.write(','.join('0x%02x' % b for b in blob) or '0')
        f.write('};\nconst RtPatch rt_patches[] = {\n')
        for group, start, o, n in patch_runs:
            f.write('    { "%s", 0x%08Xu, rt_patch_bytes + %d, %d, &rt_patch_%s },\n' % (group, start, o, n, group))
        if not patch_runs:
            f.write('    { 0, 0, 0, 0, 0 },\n')
        f.write('};\nconst unsigned rt_patch_count = %d;\n' % len(patch_runs))
        if prog.hooks or prog.wraps:
            f.write('\n')
        f.write('const RtEntry rt_table[] = {\n')
        for e in entries:
            f.write('    { 0x%08Xu, f_%08x },\n' % (e, e))
        f.write('};\nconst unsigned rt_table_count = %d;\n\n' % len(entries))
        f.write('/* How each entry is redirected into its translation: 0 = 5-byte jmp, 1 = int3 (too close\n'
                ' * to the next entry, or a body shorter than 5 bytes with no padding after it). */\n')
        f.write('const unsigned char rt_table_patch[] = {\n')
        for k in range(0, len(kinds), 32):
            f.write('    ' + ','.join(str(x) for x in kinds[k:k + 32]) + ',\n')
        f.write('};\n\n')
        f.write(wii_prepass.rdata_table(prog))
        f.write('/* The pinned retail build this translation belongs to. */\n')
        for name, value in img.items():
            f.write('const uint32_t rt_image_%s = 0x%Xu;\n' % (name, value))
    print('entry patches: %d jmp, %d int3' % (kinds.count(0), kinds.count(1)))

    print('translated %d functions (%d with unimplemented instructions)' % (len(entries), len(unimpl_funcs)))
    report_setjmp(prog)
    if args.stats or unimpl:
        total = sum(unimpl.values())
        print('unimplemented instructions: %d' % total)
        for k, v in unimpl.most_common(40):
            print('  %7d  %s' % (v, k))


if __name__ == '__main__':
    main()
