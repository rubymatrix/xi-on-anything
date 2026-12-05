"""Maps and verifies 2025-11-12 fast-path addresses from 2026-11-02.

Uses function-shape alignment between FFXiMain.2026-11-02.meta.json and
FFXiMain.2025-11-12.meta.json, then verifies every function, hook, global,
struct offset, and read-only constant against generated/all/funcs_*.c and
generated/FFXiMain.unpacked.dll.

Usage:
    python3 tools/version/map_fastpaths_2025.py
    python3 tools/version/map_fastpaths_2025.py --check-only
"""

import argparse
import glob
import json
import math
import os
import re
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__))))
META_DIR = os.path.join(ROOT, 'recomp', 'meta')
META_2025 = os.path.join(META_DIR, 'FFXiMain.2025-11-12.meta.json')
META_2026 = os.path.join(META_DIR, 'FFXiMain.2026-11-02.meta.json')
WII_JSON = os.path.join(META_DIR, 'wii.json')
BUILDS_JSON = os.path.join(META_DIR, 'builds.json')
DLL_2025 = os.path.join(ROOT, 'generated', 'FFXiMain.unpacked.dll')
FUNCS_GLOB = os.path.join(ROOT, 'generated', 'all', 'funcs_*.c')
DEFAULT_OUT = os.path.join(
    ROOT, 'recomp', 'meta', 'fastpaths_2025_11_12.json')

TEX_WRAPS = (
    'dxt_encode_rgb',
    'dxt_encode_bc2',
    'tex_normal_map',
    'd3dx_load_surface',
)
CHARS_ENV_ADDRS = (
    'scene_env_normal',
    'scene_env_normal_xf',
    'scene_env_cube',
    'scene_env_cube_xf',
)


def fmt_hex(value):
    """Formats a 32-bit address as lowercase 0x-prefixed hex."""
    return f'0x{value:08x}'


class PeImage:
    """Minimal PE reader for FFXiMain.unpacked.dll."""

    def __init__(self, path):
        with open(path, 'rb') as f:
            self.data = f.read()
        e_lfanew = struct.unpack_from('<I', self.data, 0x3c)[0]
        if self.data[e_lfanew:e_lfanew + 4] != b'PE\0\0':
            raise ValueError(f'{path}: not a PE image')
        n_sec = struct.unpack_from('<H', self.data, e_lfanew + 6)[0]
        opt_sz = struct.unpack_from('<H', self.data, e_lfanew + 20)[0]
        opt_off = e_lfanew + 24
        self.base = struct.unpack_from('<I', self.data, opt_off + 28)[0]
        self.image_size = struct.unpack_from('<I', self.data, opt_off + 56)[0]
        self.sections = {}
        self.sec_list = []
        sec_off = opt_off + opt_sz
        for i in range(n_sec):
            off = sec_off + i * 40
            name = self.data[off:off + 8].rstrip(b'\0').decode(
                'ascii', 'replace')
            vsize, vaddr, rsize, roff = struct.unpack_from(
                '<IIII', self.data, off + 8)
            info = (name, self.base + vaddr, vsize, roff, rsize)
            self.sections[name] = info
            self.sec_list.append(info)

    def read(self, va, size):
        """Reads `size` bytes at virtual address `va`."""
        for _, v0, vsz, roff, rsz in self.sec_list:
            if v0 <= va < v0 + vsz:
                off = va - v0
                if off + size <= rsz:
                    return self.data[roff + off:roff + off + size]
                out = bytearray(size)
                avail = max(0, min(size, rsz - off))
                if avail:
                    out[:avail] = self.data[roff + off:roff + off + avail]
                return bytes(out)
        return None

    def u32(self, va):
        """Reads an unsigned 32-bit little-endian word at `va`."""
        raw = self.read(va, 4)
        return struct.unpack('<I', raw)[0] if raw is not None else None

    def f32(self, va):
        """Reads an IEEE-754 float32 at `va`."""
        raw = self.read(va, 4)
        return struct.unpack('<f', raw)[0] if raw is not None else None

    def f64(self, va):
        """Reads an IEEE-754 float64 at `va`."""
        raw = self.read(va, 8)
        return struct.unpack('<d', raw)[0] if raw is not None else None

    def section_va(self, name):
        """Returns the virtual start address of section `name`."""
        return self.sections[name][1]


class RecompIndex:
    """Indexes translated 2025-11-12 functions in generated/all/funcs_*.c."""

    _FN_RE = re.compile(
        r'^void (f_[0-9a-f]{8}(?:_orig)?)\(Guest\* g\)', re.MULTILINE)
    _INSN_RE = re.compile(r'/\* ([0-9a-f]{8}): (.*?) \*/')
    _CALL_RE = re.compile(r'\bcall\s+0x(10[0-9a-f]{6})\b')
    _HEX_RE = re.compile(r'0x(10[0-9a-f]{6})\b')

    def __init__(self, pattern):
        self.locs = {}
        self.cache = {}
        self.paths = sorted(glob.glob(pattern))
        for path in self.paths:
            with open(path, 'r', encoding='utf-8') as f:
                text = f.read()
            starts = [(m.group(1), m.start())
                      for m in self._FN_RE.finditer(text)]
            for i, (name, pos) in enumerate(starts):
                end = starts[i + 1][1] if i + 1 < len(starts) else len(text)
                self.locs[name] = (path, pos, end)

    def insns(self, entry):
        """Returns list of (va, disasm) tuples for function at `entry`."""
        if entry in self.cache:
            return self.cache[entry]
        for name in (f'f_{entry:08x}_orig', f'f_{entry:08x}'):
            if name not in self.locs:
                continue
            path, pos, end = self.locs[name]
            with open(path, 'r', encoding='utf-8') as f:
                f.seek(pos)
                chunk = f.read(end - pos)
            out = [(int(a, 16), s.strip())
                   for a, s in self._INSN_RE.findall(chunk)]
            if out:
                self.cache[entry] = out
                return out
        self.cache[entry] = []
        return []

    def calls_in(self, entry):
        """Returns ordered list of (va, target_va, text) direct calls."""
        out = []
        for va, text in self.insns(entry):
            m = self._CALL_RE.search(text)
            if m:
                out.append((va, int(m.group(1), 16), text))
        return out

    def call_targets(self, entry):
        """Returns set of direct call targets inside function `entry`."""
        return {t for _, t, _ in self.calls_in(entry)}

    def mem_refs(self, entry, min_va=0x10327000):
        """Returns set of immediate addresses >= `min_va` in `entry`."""
        refs = set()
        for _, text in self.insns(entry):
            for m in self._HEX_RE.finditer(text):
                v = int(m.group(1), 16)
                if v >= min_va:
                    refs.add(v)
        return refs

    def insn_at(self, entry, va):
        """Returns (index, text) for instruction at `va` inside `entry`."""
        insns = self.insns(entry)
        for i, (a, s) in enumerate(insns):
            if a == va:
                return i, s
        return None, None

    def ret_offsets(self, entry):
        """Returns set of (next_va - entry) immediately after call insns."""
        insns = self.insns(entry)
        out = set()
        for i in range(len(insns) - 1):
            if insns[i][1].startswith('call '):
                out.add(insns[i + 1][0] - entry)
        return out

    def search_addr_refs(self, va):
        """Finds instruction comments referencing hex `va` across all files."""
        needle = f'{va:08x}'
        pat = re.compile(
            r'/\* ([0-9a-f]{8}): ([^\n]*' + needle + r'[^\n]*) \*/')
        hits = []
        for path in self.paths:
            with open(path, 'r', encoding='utf-8') as f:
                text = f.read()
            if needle not in text:
                continue
            for m in pat.finditer(text):
                hits.append((int(m.group(1), 16), m.group(2).strip()))
        return hits


class MetaAligner:
    """Aligns 2026-11-02 functions to 2025-11-12 by shape and neighborhood."""

    def __init__(self, meta26, meta25, builds):
        self.t0_26, self.t1_26 = meta26['text']
        self.t0_25, self.t1_25 = meta25['text']
        self.f26, self.s26, self.idx26 = self._index(meta26)
        self.f25, self.s25, self.idx25 = self._index(meta25)
        self.anchors = self._build_anchors(builds)

    @staticmethod
    def _index(meta):
        funcs = sorted(meta['functions'], key=lambda f: f['entry'])
        # Map switches and tail jumps to their containing function entry.
        ranges_idx = []
        for f in funcs:
            e = f['entry']
            for lo, hi in f['ranges']:
                ranges_idx.append((lo, hi, e))
        ranges_idx.sort()

        def owner(va):
            lo, hi = 0, len(ranges_idx) - 1
            while lo <= hi:
                mid = (lo + hi) // 2
                r0, r1, ent = ranges_idx[mid]
                if va < r0:
                    hi = mid - 1
                elif va >= r1:
                    lo = mid + 1
                else:
                    return ent
            return None

        sw_map = {}
        for sw in meta.get('switches', []):
            ent = owner(sw['at'])
            if ent is not None:
                sw_map.setdefault(ent, []).append(
                    (sw['at'] - ent, len(sw['targets'])))
        tj_map = {}
        for tj in meta.get('tail_jumps', []):
            ent = owner(tj)
            if ent is not None:
                tj_map.setdefault(ent, []).append(tj - ent)

        shapes = []
        by_entry = {}
        for i, f in enumerate(funcs):
            e = f['entry']
            rel_ranges = tuple((lo - e, hi - lo) for lo, hi in f['ranges'])
            sw_sig = tuple(sorted(sw_map.get(e, [])))
            tj_sig = tuple(sorted(tj_map.get(e, [])))
            shapes.append((rel_ranges, bool(f.get('thunk', False)),
                           sw_sig, tj_sig))
            by_entry[e] = i
        return funcs, shapes, by_entry

    def _build_anchors(self, builds):
        b25 = builds['2025-11-12']
        b26 = builds['2026-11-02']
        anchors = []
        for sec in ('addresses', 'wraps', 'hooks', 'modern', 'crt'):
            d25, d26 = b25.get(sec, {}), b26.get(sec, {})
            for k in set(d25) & set(d26):
                a25, a26 = int(d25[k], 16), int(d26[k], 16)
                if self.t0_26 <= a26 < self.t1_26:
                    anchors.append((a26, a25 - a26))
        anchors.sort()
        return anchors

    def _est_delta(self, a26):
        best = min(self.anchors, key=lambda kv: abs(kv[0] - a26))
        return best[1]

    def in_text26(self, va):
        """Returns True if `va` lies inside 2026-11-02 .text."""
        return self.t0_26 <= va < self.t1_26

    def find_owner26(self, va):
        """Returns (func_index, entry, offset) containing `va` in 2026-11-02."""
        for i, f in enumerate(self.f26):
            for lo, hi in f['ranges']:
                if lo <= va < hi:
                    return i, f['entry'], va - f['entry']
        return None, None, None

    def match_entry(self, entry26):
        """Matches a 2026-11-02 function entry to 2025-11-12."""
        if entry26 not in self.idx26:
            return None, 0
        i26 = self.idx26[entry26]
        sh = self.s26[i26]
        d_est = self._est_delta(entry26)
        cands = []
        for i25, sh25 in enumerate(self.s25):
            if sh25 != sh:
                continue
            e25 = self.f25[i25]['entry']
            nb = 0
            for off in range(-8, 9):
                if off == 0:
                    continue
                j26, j25 = i26 + off, i25 + off
                if 0 <= j26 < len(self.s26) and 0 <= j25 < len(self.s25):
                    if self.s26[j26] == self.s25[j25]:
                        nb += 1
            cands.append((nb, -abs((e25 - entry26) - d_est), e25))
        if not cands:
            return None, 0
        cands.sort(reverse=True)
        return cands[0][2], cands[0][0]

    def match_code_site(self, va26):
        """Matches a mid-function code address in 2026-11-02 to 2025-11-12."""
        _, e26, off = self.find_owner26(va26)
        if e26 is None:
            return None, None, 0
        e25, nb = self.match_entry(e26)
        if e25 is None:
            return None, None, 0
        return e25 + off, e25, nb


class Verifier:
    """Runs independent verification of every 2025-11-12 address/hook/wrap."""

    def __init__(self, aligner, recomp, pe, wii26, builds):
        self.aligner = aligner
        self.recomp = recomp
        self.pe = pe
        self.wii26 = wii26
        self.builds = builds
        self.b25 = builds['2025-11-12']
        self.b26 = builds['2026-11-02']
        self.b25_12 = builds['2025-12-26']

        self.wii_addrs = {}
        self.wii_hooks = {}
        self.wii_wraps = {}
        self.builds_addrs = {}
        self.builds_wraps = {}
        self.evidence = {}
        self.unverified = []
        self.struct_notes = {}

    def record(self, bucket, key, va, why):
        """Records a verified address and checks consistency on duplicates."""
        full = f'{bucket}.{key}'
        target = {
            'wii.addresses': self.wii_addrs,
            'wii.hooks': self.wii_hooks,
            'wii.wraps': self.wii_wraps,
            'builds.addresses': self.builds_addrs,
            'builds.wraps': self.builds_wraps,
        }[bucket]
        if key in target and target[key] != va:
            raise AssertionError(
                f'{full}: conflicting values {fmt_hex(target[key])} vs '
                f'{fmt_hex(va)} ({why})')
        target[key] = va
        self.evidence.setdefault(full, []).append(why)

    def fail(self, bucket, key, why):
        """Records an unverified item instead of guessing."""
        self.unverified.append({'item': f'{bucket}.{key}', 'reason': why})

    def _expect(self, cond, msg):
        if not cond:
            raise AssertionError(msg)

    def _check_f32(self, va, expected, label, tol=0.0):
        got = self.pe.f32(va)
        self._expect(got is not None, f'{label}: unreadable @ {fmt_hex(va)}')
        if tol == 0.0:
            self._expect(
                got == expected,
                f'{label} @ {fmt_hex(va)}: got {got!r}, want {expected!r}')
        else:
            self._expect(
                math.isclose(got, expected, rel_tol=tol, abs_tol=tol),
                f'{label} @ {fmt_hex(va)}: got {got!r}, want {expected!r}')

    def _check_u32(self, va, expected, label):
        got = self.pe.u32(va)
        self._expect(
            got == expected,
            f'{label} @ {fmt_hex(va)}: got {got:#x}, want {expected:#x}')

    def _check_f64(self, va, expected, label):
        got = self.pe.f64(va)
        self._expect(
            got == expected,
            f'{label} @ {fmt_hex(va)}: got {got!r}, want {expected!r}')

    def _map_wii_wrap(self, key):
        va26 = int(self.wii26['wraps'][key], 16)
        va25, nb = self.aligner.match_entry(va26)
        self._expect(va25 is not None, f'wrap.{key}: no shape match')
        return va25, nb

    def _map_wii_addr_fn(self, key):
        va26 = int(self.wii26['addresses'][key], 16)
        va25, nb = self.aligner.match_entry(va26)
        self._expect(va25 is not None, f'addr.{key}: no shape match')
        return va25, nb

    def _map_builds_wrap(self, key):
        va26 = int(self.b26['wraps'][key], 16)
        va25, nb = self.aligner.match_entry(va26)
        self._expect(va25 is not None, f'builds.wrap.{key}: no shape match')
        return va25, nb

    def _find_ref_by_pattern(self, fn_va, regex, label):
        for _, text in self.recomp.insns(fn_va):
            m = re.search(regex, text)
            if m:
                return int(m.group(1), 16)
        raise AssertionError(
            f'{label}: pattern {regex!r} not found in f_{fn_va:08x}')

    def _find_all_refs_by_pattern(self, fn_va, regex):
        out = []
        for a, text in self.recomp.insns(fn_va):
            m = re.search(regex, text)
            if m:
                out.append((a, int(m.group(1), 16), text))
        return out

    def _find_unique_const(self, fn_va, regex, bits, label):
        matches = sorted({
            v for _, v, _ in self._find_all_refs_by_pattern(fn_va, regex)
            if self.pe.u32(v) == bits
        })
        self._expect(
            len(matches) == 1,
            f'{label}: expected 1 match for {bits:#010x} in f_{fn_va:08x}, '
            f'got {[fmt_hex(x) for x in matches]}')
        return matches[0]

    def verify_mathfast_and_ftol(self):
        """Verifies mathfast (5 wraps) and ftol (1 wrap)."""
        mul, _ = self._map_wii_wrap('mat_mul')
        mul_insns = [s for _, s in self.recomp.insns(mul)]
        self._expect(mul_insns[0] == 'sub esp, 0x40', 'mat_mul prologue')
        self._expect(mul_insns[-1] == 'ret 4', 'mat_mul epilogue')
        self._expect('cmp edx, 4' in mul_insns, 'mat_mul 4-col loop')
        self.record('wii.wraps', 'mat_mul', mul, '4x4 multiply loop + ret 4')

        rot_checks = {
            'mat_rot_x': ('fst dword ptr [esp + 0x14]',
                          'fstp dword ptr [esp + 0x18]'),
            'mat_rot_y': ('fst dword ptr [esp]',
                          'fstp dword ptr [esp + 8]'),
            'mat_rot_z': ('fst dword ptr [esp]',
                          'fstp dword ptr [esp + 4]'),
        }
        for key, needles in rot_checks.items():
            va, _ = self._map_wii_wrap(key)
            insns = [s for _, s in self.recomp.insns(va)]
            self._expect('fsin' in insns and 'fcos' in insns,
                         f'{key}: missing fsin/fcos')
            self._expect(mul in self.recomp.call_targets(va),
                         f'{key}: does not call mat_mul')
            for needle in needles:
                self._expect(needle in insns, f'{key}: missing {needle}')
            self._expect(insns[-1] == 'ret 4', f'{key}: ret 4')
            self.record('wii.wraps', key, va,
                        f'fsin/fcos + calls mat_mul {fmt_hex(mul)}')

        xf, _ = self._map_wii_wrap('vec_xform')
        xf_insns = [s for _, s in self.recomp.insns(xf)]
        self._expect('fld dword ptr [ecx + 0x30]' in xf_insns, 'vec_xform x')
        self._expect('fstp dword ptr [edx + 0xc]' in xf_insns, 'vec_xform w')
        self._expect(xf_insns[-1] == 'ret 8', 'vec_xform ret 8')
        self.record('wii.wraps', 'vec_xform', xf, 'vec4 x mat4 + ret 8')

        ftol, _ = self._map_wii_wrap('ftol')
        crt_ftol = int(self.b25['crt']['ftol'], 16)
        self._expect(ftol == crt_ftol, 'ftol != builds.json crt.ftol')
        ft_insns = [s for _, s in self.recomp.insns(ftol)]
        self._expect('or ah, 0xc' in ft_insns and
                     'fistp qword ptr [ebp - 0xc]' in ft_insns,
                     'ftol body mismatch')
        self.record('wii.wraps', 'ftol', ftol,
                    'matches builds.json crt.ftol + fistp qword')

    def verify_kzpose(self):
        """Verifies kz_pose wrap and all 26 kz_* helper/data addresses."""
        kp, _ = self._map_wii_wrap('kz_pose')
        kp_calls = self.recomp.call_targets(kp)
        # Verify return-site offsets used by host/kzpose_core.c.
        kp_rets = self.recomp.ret_offsets(kp)
        for off in (0x129, 0x140, 0x1b5, 0x1e4, 0x1f3, 0x1ff):
            self._expect(off in kp_rets,
                         f'kz_pose return offset +0x{off:x} missing')
        self.record('wii.wraps', 'kz_pose', kp,
                    'calls 8 pose helpers + 6 return offsets verified')

        direct_helpers = (
            'kz_elem_find', 'kz_prepare', 'kz_calc_motion', 'kz_local',
            'kz_bones', 'kz_game_status', 'kz_lookat', 'kz_lookat_rest',
        )
        h = {}
        for key in direct_helpers:
            va, _ = self._map_wii_addr_fn(key)
            self._expect(va in kp_calls,
                         f'{key} ({fmt_hex(va)}) not called by kz_pose')
            h[key] = va
            self.record('wii.addresses', key, va,
                        f'direct callee of kz_pose {fmt_hex(kp)}')

        que_calc, _ = self._map_wii_addr_fn('kz_que_calc')
        scene_res_mgr = int(self.b25['addresses']['scene_res_mgr'], 16)
        scene_res_get = int(self.b25['addresses']['scene_res_get'], 16)
        self._expect(scene_res_mgr in self.recomp.mem_refs(que_calc),
                     'kz_que_calc missing scene_res_mgr')
        self._expect(scene_res_get in self.recomp.call_targets(que_calc),
                     'kz_que_calc missing scene_res_get')
        self.record('wii.addresses', 'kz_que_calc', que_calc,
                    'loads scene_res_mgr and calls scene_res_get')

        # Extract globals directly from kz_prepare (h['kz_prepare']).
        prep = h['kz_prepare']
        res_mgr = self._find_ref_by_pattern(
            prep, r'mov ecx, dword ptr \[(0x10[0-9a-f]{6})\]', 'kz_res_mgr')
        self._expect(res_mgr == scene_res_mgr, 'kz_res_mgr != scene_res_mgr')
        skd = self._find_ref_by_pattern(
            prep, r'mov dword ptr \[(0x10[0-9a-f]{6})\], eax', 'kz_skd')
        count = self._find_ref_by_pattern(
            prep, r'mov dword ptr \[(0x10[0-9a-f]{6})\], ecx', 'kz_count')
        self._expect(count == int(self.b25['addresses']['scene_bones'], 16),
                     'kz_count != scene_bones')
        # Second and third `mov dword ptr [...], ecx` are kz_mats and kz_flags.
        ecx_stores = self._find_all_refs_by_pattern(
            prep, r'mov dword ptr \[(0x10[0-9a-f]{6})\], ecx')
        self._expect(len(ecx_stores) >= 3, 'kz_prepare ecx stores')
        mats = ecx_stores[1][1]
        flags = ecx_stores[2][1]
        self._expect(mats == int(self.b25['addresses']['scene_palette'], 16),
                     'kz_mats != scene_palette')
        self.record('wii.addresses', 'kz_res_mgr', res_mgr,
                    'from kz_prepare == scene_res_mgr')
        self.record('wii.addresses', 'kz_skd', skd, 'from kz_prepare')
        self.record('wii.addresses', 'kz_count', count,
                    'from kz_prepare == scene_bones')
        self.record('wii.addresses', 'kz_mats', mats,
                    'from kz_prepare == scene_palette')
        self.record('wii.addresses', 'kz_flags', flags, 'from kz_prepare')

        # kz_done from kz_bones (`mov dword ptr [edx*4 + 0x...], 1`).
        done = self._find_ref_by_pattern(
            h['kz_bones'],
            r'mov dword ptr \[[a-z]{3}\*4 \+ (0x10[0-9a-f]{6})\], 1',
            'kz_done')
        self._expect(done in self.recomp.mem_refs(h['kz_lookat_rest']),
                     'kz_done not referenced in kz_lookat_rest')
        self.record('wii.addresses', 'kz_done', done,
                    'from kz_bones and kz_lookat_rest')

        # kz_work_a, kz_work_b, kz_static_*, kz_ones3 from kz_calc_motion.
        cm = h['kz_calc_motion']
        static_init = self._find_ref_by_pattern(
            cm, r'mov al, byte ptr \[(0x10[0-9a-f]{6})\]', 'kz_static_init')
        static_quat = self._find_ref_by_pattern(
            cm, r'mov ecx, (0x10[0-9a-f]{6})$', 'kz_static_quat')
        self._expect(static_quat == static_init + 4, 'kz_static_quat layout')
        pushes = [p for p in self._find_all_refs_by_pattern(
            cm, r'push (0x10[0-9a-f]{6})$') if p[1] >= 0x10327000]
        self._expect(len(pushes) >= 4, 'kz_calc_motion pushes')
        static_zero = pushes[0][1]
        ones3 = pushes[1][1]
        work_a = pushes[2][1]
        work_b = pushes[3][1]
        self._expect(static_zero == static_quat + 0x10, 'kz_static_zero layout')
        for i in range(3):
            self._check_u32(ones3 + 4 * i, 0x3f800000, f'kz_ones3[{i}]')
        self._expect(work_a in self.recomp.mem_refs(h['kz_local']),
                     'kz_work_a not in kz_local')
        self.record('wii.addresses', 'kz_static_init', static_init,
                    'from kz_calc_motion')
        self.record('wii.addresses', 'kz_static_quat', static_quat,
                    'from kz_calc_motion (+4)')
        self.record('wii.addresses', 'kz_static_zero', static_zero,
                    'from kz_calc_motion (+0x14)')
        self.record('wii.addresses', 'kz_ones3', ones3,
                    'from kz_calc_motion; [1.0f, 1.0f, 1.0f] verified')
        self.record('wii.addresses', 'kz_work_a', work_a,
                    'from kz_calc_motion and kz_local')
        self.record('wii.addresses', 'kz_work_b', work_b,
                    'from kz_calc_motion')

        # Constants from kz_lookat, kz_que_calc's callee, and kz_local's callee.
        c_one = self._find_ref_by_pattern(
            h['kz_lookat'], r'fsub dword ptr \[(0x10[0-9a-f]{6})\]', 'kz_c_one')
        c_zero = self._find_ref_by_pattern(
            h['kz_lookat'], r'fcomp dword ptr \[(0x10[0-9a-f]{6})\]',
            'kz_c_zero')
        self._check_u32(c_one, 0x3f800000, 'kz_c_one')
        self._check_u32(c_zero, 0x00000000, 'kz_c_zero')
        self.record('wii.addresses', 'kz_c_one', c_one,
                    'from kz_lookat; 0x3f800000 (1.0f)')
        self.record('wii.addresses', 'kz_c_zero', c_zero,
                    'from kz_lookat; 0x00000000 (0.0f)')

        # kz_c_eps from kz_que_calc's 3rd callee (f_10019860).
        qc_callees = [t for _, t, _ in self.recomp.calls_in(que_calc)]
        c_eps = self._find_ref_by_pattern(
            qc_callees[-1], r'fcomp dword ptr \[(0x10[0-9a-f]{6})\]',
            'kz_c_eps')
        self._check_u32(c_eps, 0x38d1b717, 'kz_c_eps')
        self.record('wii.addresses', 'kz_c_eps', c_eps,
                    f'from f_{qc_callees[-1]:08x}; 0x38d1b717 (1e-4f)')

        # kz_d_one and kz_d_zero from kz_local's quat normalize callee.
        d_one, d_zero = None, None
        for callee in self.recomp.call_targets(h['kz_local']):
            for _, text in self.recomp.insns(callee):
                m0 = re.search(r'fcom qword ptr \[(0x10[0-9a-f]{6})\]', text)
                m1 = re.search(r'fdivr qword ptr \[(0x10[0-9a-f]{6})\]', text)
                if m0:
                    d_zero = int(m0.group(1), 16)
                if m1:
                    d_one = int(m1.group(1), 16)
        self._expect(d_one is not None and d_zero is not None,
                     'kz_d_one/kz_d_zero not found in kz_local callees')
        self._check_f64(d_one, 1.0, 'kz_d_one')
        self._check_f64(d_zero, 0.0, 'kz_d_zero')
        self.record('wii.addresses', 'kz_d_one', d_one, '1.0 f64 in .rdata')
        self.record('wii.addresses', 'kz_d_zero', d_zero, '0.0 f64 in .rdata')

    def verify_calclight(self):
        """Verifies calc_light wrap and all 24 calclight_* addresses."""
        cl, _ = self._map_wii_wrap('calc_light')
        rets = self.recomp.ret_offsets(cl)
        for off in (0x12, 0xf1, 0x37c, 0x3f1, 0x40a, 0x447, 0x459, 0x463,
                    0x47f, 0x48a, 0x498, 0x78d, 0x842):
            self._expect(off in rets,
                         f'calc_light return offset +0x{off:x} missing')
        self.record('wii.wraps', 'calc_light', cl,
                    'all 13 return offsets verified')

        cl_calls = self.recomp.call_targets(cl)
        for key in ('calclight_fn_dt', 'calclight_fn_lookup',
                    'calclight_fn_ambient', 'calclight_fn_fog',
                    'calclight_fn_area', 'calclight_fn_target'):
            va, _ = self._map_wii_addr_fn(key)
            self._expect(va in cl_calls,
                         f'{key} ({fmt_hex(va)}) not called by calc_light')
            self.record('wii.addresses', key, va,
                        f'direct callee of calc_light {fmt_hex(cl)}')
        self._expect(
            self.wii_addrs['calclight_fn_dt'] ==
            int(self.b25['wraps']['frame_dt'], 16),
            'calclight_fn_dt != frame_dt')

        # Extract globals directly from calc_light.
        slots = self._find_ref_by_pattern(
            cl, r'mov ebp, (0x10[0-9a-f]{6})$', 'calclight_slots')
        slots_end = self._find_ref_by_pattern(
            cl, r'cmp ebp, (0x10[0-9a-f]{6})$', 'calclight_slots_end')
        self._expect(slots_end == slots + 0x1a0, 'slots_end != slots + 0x1a0')
        self._expect(slots == int(self.b25['addresses']['scene_actor_lights'],
                                  16), 'calclight_slots != scene_actor_lights')
        top = self._find_ref_by_pattern(
            cl, r'mov dword ptr \[(0x10[0-9a-f]{6})\], eax', 'calclight_top')
        ambient = self._find_ref_by_pattern(
            cl, r'mov dword ptr \[(0x10[0-9a-f]{6})\], 0x80707070',
            'calclight_ambient')
        self._expect(
            ambient == int(self.b25['addresses']['scene_actor_ambient'], 16),
            'calclight_ambient != scene_actor_ambient')
        # Find env right before calclight_fn_ambient and area right before
        # calclight_fn_area.
        fn_amb = self.wii_addrs['calclight_fn_ambient']
        fn_area = self.wii_addrs['calclight_fn_area']
        insns_cl = self.recomp.insns(cl)
        env, area = None, None
        for i, (_, text) in enumerate(insns_cl):
            if text == f'call {fmt_hex(fn_amb)}' and env is None:
                for j in range(max(0, i - 6), i):
                    m = re.search(
                        r'mov ecx, dword ptr \[(0x10[0-9a-f]{6})\]',
                        insns_cl[j][1])
                    if m:
                        env = int(m.group(1), 16)
            if text == f'call {fmt_hex(fn_area)}' and area is None:
                for j in range(max(0, i - 6), i):
                    m = re.search(
                        r'mov ecx, dword ptr \[(0x10[0-9a-f]{6})\]',
                        insns_cl[j][1])
                    if m:
                        area = int(m.group(1), 16)
        self._expect(env is not None and area is not None,
                     'calclight_env/calclight_area not found')
        self._expect(env == int(self.b25['addresses']['scene_env'], 16),
                     'calclight_env != scene_env')
        self._expect(area != env, 'calclight_area == calclight_env')
        target = self._find_ref_by_pattern(
            cl, r'mov ecx, (0x10[0-9a-f]{6})$', 'calclight_target')

        for key, va in (('calclight_slots', slots),
                        ('calclight_slots_end', slots_end),
                        ('calclight_top', top),
                        ('calclight_ambient', ambient),
                        ('calclight_env', env),
                        ('calclight_area', area),
                        ('calclight_target', target)):
            self.record('wii.addresses', key, va, 'from calc_light body')

        # Extract all 10 constants in calc_light and assert uniqueness + bits.
        const_specs = [
            ('calclight_k_dt', r'fmul dword ptr \[(0x10[0-9a-f]{6})\]',
             0x3ecccccd, '0.4f'),
            ('calclight_k_one', r'fcomp dword ptr \[(0x10[0-9a-f]{6})\]',
             0x3f800000, '1.0f'),
            ('calclight_k_floor', r'fcom dword ptr \[(0x10[0-9a-f]{6})\]',
             0x38d1b717, '1e-4f'),
            ('calclight_k_dirkey', r'fcomp dword ptr \[(0x10[0-9a-f]{6})\]',
             0x3a83126f, '1e-3f'),
            ('calclight_k_flash_lim', r'fcomp dword ptr \[(0x10[0-9a-f]{6})\]',
             0x41a00000, '20.0f'),
            ('calclight_k_flash_top', r'fld dword ptr \[(0x10[0-9a-f]{6})\]',
             0x42200000, '40.0f'),
            ('calclight_k_flash_scale', r'fmul dword ptr \[(0x10[0-9a-f]{6})\]',
             0x3d4ccccd, '0.05f'),
            ('calclight_k_flash_add', r'fmul dword ptr \[(0x10[0-9a-f]{6})\]',
             0x435c0000, '220.0f'),
            ('calclight_k_zero', r'fcomp dword ptr \[(0x10[0-9a-f]{6})\]',
             0x00000000, '0.0f'),
            ('calclight_k_255', r'fcomp dword ptr \[(0x10[0-9a-f]{6})\]',
             0x437f0000, '255.0f'),
        ]
        for key, pat, bits, desc in const_specs:
            va = self._find_unique_const(cl, pat, bits, key)
            self.record('wii.addresses', key, va,
                        f'from calc_light; {bits:#010x} ({desc})')

        # calclight_k_norm0 from vector-normalize callee of calc_light.
        norm0 = None
        for callee in cl_calls:
            for _, text in self.recomp.insns(callee):
                m = re.search(r'fld dword ptr \[(0x10[0-9a-f]{6})\]', text)
                if m:
                    cand = int(m.group(1), 16)
                    if self.pe.u32(cand) == 0x4b18967f:
                        norm0 = cand
                        break
            if norm0 is not None:
                break
        self._expect(norm0 is not None, 'calclight_k_norm0 not found')
        self.record('wii.addresses', 'calclight_k_norm0', norm0,
                    'from vec_norm callee; 0x4b18967f (1e7f)')

    def verify_envfast(self):
        """Verifies env_fog, env_dist, env_light, env_clip and env_* addrs."""
        efog, _ = self._map_wii_wrap('env_fog')
        edist, _ = self._map_wii_wrap('env_dist')
        elight, _ = self._map_wii_wrap('env_light')
        eclip, _ = self._map_wii_wrap('env_clip')

        self._expect(efog == int(self.b25['addresses']['scene_fog'], 16),
                     'env_fog != scene_fog')
        self._expect(elight == int(self.b25['addresses']['scene_ambient'], 16),
                     'env_light != scene_ambient')
        self._expect(edist in self.recomp.call_targets(efog),
                     'env_fog does not call env_dist')
        self._expect(edist in self.recomp.call_targets(eclip),
                     'env_clip does not call env_dist')
        self.record('wii.wraps', 'env_fog', efog,
                    '== scene_fog; calls env_dist and ftol')
        self.record('wii.wraps', 'env_dist', edist,
                    'called by env_fog and env_clip')
        self.record('wii.wraps', 'env_light', elight, '== scene_ambient')
        self.record('wii.wraps', 'env_clip', eclip, 'calls env_dist')

        # Extract env_dist refs.
        k_far = self._find_ref_by_pattern(
            edist, r'fcomp dword ptr \[(0x10[0-9a-f]{6})\]', 'env_k_far')
        self._check_u32(k_far, 0x43fa0000, 'env_k_far')
        flds = self._find_all_refs_by_pattern(
            edist, r'fld dword ptr \[(0x10[0-9a-f]{6})\]')
        # Order in env_dist: 1.0, 1.0, k_a, k_b, 0.5
        k_a = flds[2][1]
        k_b = flds[3][1]
        half = flds[4][1]
        self._check_u32(half, 0x3f000000, 'chars_b_half')
        fmuls = self._find_all_refs_by_pattern(
            edist, r'fmul dword ptr \[(0x10[0-9a-f]{6})\]')
        # First branch (kind != 1) multiplies k_d; second (kind == 1) k_c.
        k_d = fmuls[0][1]
        k_c = fmuls[1][1]
        self._expect(k_b == k_a + 0x10 and k_d == k_c + 0x10,
                     'env_k_a..d spacing')

        # Extract env_fog k_255.
        k_255 = self._find_ref_by_pattern(
            efog, r'fmul dword ptr \[(0x10[0-9a-f]{6})\]', 'env_k_255')
        self._check_u32(k_255, 0x437f0000, 'env_k_255')

        # Extract env_light refs.
        gate = self._find_ref_by_pattern(
            elight, r'mov eax, dword ptr \[(0x10[0-9a-f]{6})\]', 'env_gate')
        self._expect(gate == int(self.b25['modern']['disp_mode'], 16),
                     'env_gate != disp_mode')
        k_08 = self._find_ref_by_pattern(
            elight, r'fcomp dword ptr \[(0x10[0-9a-f]{6})\]', 'env_k_08')
        self._check_u32(k_08, 0x3f4ccccd, 'env_k_08')
        k_128 = self._find_ref_by_pattern(
            elight, r'fmul dword ptr \[(0x10[0-9a-f]{6})\]', 'env_k_128')
        self._check_u32(k_128, 0x43000000, 'env_k_128')

        # env_k_u16 from gamma callee of env_light (f_10016f10).
        k_u16 = None
        for callee in self.recomp.call_targets(elight):
            for _, text in self.recomp.insns(callee):
                m = re.search(r'fmul dword ptr \[(0x10[0-9a-f]{6})\]', text)
                if m and self.pe.u32(int(m.group(1), 16)) == 0x381333c6:
                    k_u16 = int(m.group(1), 16)
                    break
            if k_u16 is not None:
                break
        self._expect(k_u16 is not None, 'env_k_u16 not found')

        for key, va, why in (
            ('env_gate', gate, 'from env_light == disp_mode'),
            ('env_k_a', k_a, 'from env_dist (kind != 1)'),
            ('env_k_b', k_b, 'from env_dist (kind == 1)'),
            ('env_k_c', k_c, 'from env_dist (kind == 1)'),
            ('env_k_d', k_d, 'from env_dist (kind != 1)'),
            ('env_k_far', k_far, 'from env_dist; 0x43fa0000 (500.0f)'),
            ('env_k_255', k_255, 'from env_fog; 0x437f0000 (255.0f)'),
            ('env_k_08', k_08, 'from env_light; 0x3f4ccccd (0.8f)'),
            ('env_k_128', k_128, 'from env_light; 0x43000000 (128.0f)'),
            ('env_k_u16', k_u16, 'from gamma helper; 0x381333c6'),
            ('chars_b_half', half, 'from env_dist; 0x3f000000 (0.5f)'),
        ):
            self.record('wii.addresses', key, va, why)

    def verify_uifast(self):
        """Verifies km_proc, name2_line, name2_draw, and km_*/name2_* addrs."""
        km, _ = self._map_wii_wrap('km_proc')
        km_calls = [t for _, t, _ in self.recomp.calls_in(km)]
        self._expect(len(km_calls) == 8, f'km_proc calls count {len(km_calls)}')
        km_items = self._find_ref_by_pattern(
            km, r'mov eax, dword ptr \[(0x10[0-9a-f]{6})\]', 'km_items')
        f_zone, f_serial, f_list, f_flag, f_slot, f_true, f_count, f_resize = (
            km_calls)
        self._expect(self.pe.read(f_true, 3) == b'\xb0\x01\xc3',
                     'km_f_true is not mov al, 1; ret')

        self.record('wii.wraps', 'km_proc', km,
                    '8-call KmItem::Proc structure verified')
        for key, va in (('km_items', km_items), ('km_f_zone', f_zone),
                        ('km_f_serial', f_serial), ('km_f_list', f_list),
                        ('km_f_flag', f_flag), ('km_f_true', f_true),
                        ('km_f_resize', f_resize)):
            self.record('wii.addresses', key, va, 'directly from km_proc')

        # Audit item-index struct offsets in 2025-11-12 vs host/uifast_core.h.
        km_table = self._find_ref_by_pattern(
            f_slot, r'lea eax, \[edx \+ eax\*4 \+ (0x[0-9a-f]+)\]', 'KM_TABLE')
        km_table1 = self._find_ref_by_pattern(
            f_count, r'lea edi, \[edi \+ eax\*4 \+ (0x[0-9a-f]+)\]',
            'KM_TABLE1')
        f_size = self.recomp.calls_in(f_count)[0][1]
        km_sizes = self._find_ref_by_pattern(
            f_size, r'mov al, byte ptr \[eax \+ ecx \+ (0x[0-9a-f]+)\]',
            'KM_SIZES')
        km_serial = self._find_ref_by_pattern(
            f_serial, r'cmp eax, dword ptr \[ecx \+ (0x[0-9a-f]+)\]',
            'KM_SERIAL')
        self.struct_notes['km_proc'] = {
            'note': (
                'In 2025-11-12, all four item-index offsets in '
                'host/uifast_core.h sit 8 bytes earlier than in 2026-11-02. '
                'Parameterize these offsets by build before enabling km_proc '
                'on 2025-11-12.'
            ),
            'offsets_2025_11_12': {
                'KM_TABLE': hex(km_table),
                'KM_TABLE1': hex(km_table1),
                'KM_SIZES': hex(km_sizes),
                'KM_SERIAL': hex(km_serial),
            },
            'offsets_2026_11_02': {
                'KM_TABLE': '0x9868',
                'KM_TABLE1': '0x9894',
                'KM_SIZES': '0x19891',
                'KM_SERIAL': '0x198c8',
            },
        }

        n2, _ = self._map_wii_wrap('name2_line')
        n2_insns = [s for _, s in self.recomp.insns(n2)]
        self._expect(n2_insns[0] == 'cmp word ptr [ecx + 0xb2], 0',
                     'name2_line gate')
        n2_inner = self.recomp.calls_in(n2)[0][1]
        set_xf, _ = self._map_wii_addr_fn('name2_set_transform')
        self._expect(set_xf in self.recomp.call_targets(n2_inner),
                     'name2_set_transform not called by name2 inner')
        n2_draw, n2_owner, _ = self.aligner.match_code_site(
            int(self.wii26['hooks']['name2_draw'], 16))
        self._expect(n2_owner == n2_inner, 'name2_draw not in name2 inner')
        _, insn = self.recomp.insn_at(n2_inner, n2_draw)
        self._expect(insn is not None and insn.startswith('call 0x'),
                     f'name2_draw unexpected insn: {insn}')
        self.record('wii.wraps', 'name2_line', n2, 'checks +0xb2, calls inner')
        self.record('wii.addresses', 'name2_set_transform', set_xf,
                    'called with push 0x100 in name2 inner')
        self.record('wii.hooks', 'name2_draw', n2_draw,
                    f'DrawPrimitiveUP call ({insn}) in f_{n2_inner:08x}')

    def verify_uipkt(self):
        """Verifies all 5 uipkt wraps and all 12 uipkt_*/ui_rect addresses."""
        sprite, _ = self._map_wii_wrap('ui_sprite')
        build, _ = self._map_wii_wrap('ui_build')
        build2, _ = self._map_wii_wrap('ui_build2')
        glyph, _ = self._map_wii_wrap('ui_glyph')
        scaled, _ = self._map_wii_wrap('ui_scaled')

        err, _ = self._map_wii_addr_fn('uipkt_err')
        mod, _ = self._map_wii_addr_fn('uipkt_mod')
        up, _ = self._map_wii_addr_fn('uipkt_up')

        self._expect(self.pe.read(err, 1) == b'\xc3', 'uipkt_err != ret')
        self._expect(err in self.recomp.call_targets(sprite),
                     'ui_sprite missing uipkt_err')
        self._expect(up in self.recomp.call_targets(sprite),
                     'ui_sprite missing uipkt_up')
        self._expect(sprite in self.recomp.call_targets(build) and
                     mod in self.recomp.call_targets(build),
                     'ui_build missing ui_sprite/uipkt_mod')
        self._expect(sprite in self.recomp.call_targets(build2) and
                     mod in self.recomp.call_targets(build2),
                     'ui_build2 missing ui_sprite/uipkt_mod')
        self._expect(mod in self.recomp.call_targets(glyph) and
                     up in self.recomp.call_targets(glyph),
                     'ui_glyph missing uipkt_mod/uipkt_up')
        self._expect(up in self.recomp.call_targets(scaled),
                     'ui_scaled missing uipkt_up')

        for k, v in (('ui_sprite', sprite), ('ui_build', build),
                     ('ui_build2', build2), ('ui_glyph', glyph),
                     ('ui_scaled', scaled)):
            self.record('wii.wraps', k, v, 'verified uipkt call graph')
        self.record('wii.addresses', 'uipkt_err', err, '0xc3 ret in ui_sprite')
        self.record('wii.addresses', 'uipkt_mod', mod,
                    'called by ui_build/ui_build2/ui_glyph')
        self.record('wii.addresses', 'uipkt_up', up,
                    'DrawPrimitiveUP path called by ui_sprite/glyph/scaled')

        # Extract clip rect (unique base with +0/+2/+4/+6 refs) and constants.
        build_refs = self.recomp.mem_refs(build)
        clip_cands = sorted(
            v for v in build_refs
            if all((v + off) in build_refs for off in (2, 4, 6)))
        self._expect(len(clip_cands) == 1,
                     f'uipkt_clip candidates: {clip_cands}')
        clip = clip_cands[0]
        self.record('wii.addresses', 'uipkt_clip', clip,
                    '4x int16 clip rect in ui_build')
        self.record('wii.addresses', 'ui_rect', clip, 'alias of uipkt_clip')

        fp_pat = r'(?:fld|fsub|fcomp|fmul) dword ptr \[(0x10[0-9a-f]{6})\]'
        for key, fn_va, bits in (
            ('uipkt_k_zero', build, 0x00000000),
            ('uipkt_k_one', build, 0x3f800000),
            ('uipkt_k_half', build, 0x3f000000),
            ('uipkt_k_mhalf', build, 0xbf000000),
            ('uipkt_k_16', glyph, 0x41800000),
            ('uipkt_k_64th', glyph, 0x3c800000),
            ('uipkt_k_128th', glyph, 0x3c000000),
        ):
            va = self._find_unique_const(fn_va, fp_pat, bits, key)
            self.record('wii.addresses', key, va,
                        f'from f_{fn_va:08x}; {bits:#010x}')

    def verify_kzdraw(self):
        """Verifies kz_draw, pose, pose_camera, and all kzdraw_* addresses."""
        kd, _ = self._map_wii_wrap('kz_draw')
        pose, _ = self._map_wii_wrap('pose')
        part, _ = self._map_wii_addr_fn('kzdraw_part')
        part_end, _ = self._map_wii_addr_fn('kzdraw_part_end')
        light_f, _ = self._map_wii_addr_fn('kzdraw_light_f')

        kd_calls = self.recomp.call_targets(kd)
        part_calls = self.recomp.call_targets(part)
        self._expect(self.wii_wraps['kz_pose'] in
                     self.recomp.call_targets(pose), 'pose misses kz_pose')
        self._expect(pose in kd_calls and part_end in kd_calls,
                     'kz_draw misses pose/part_end')
        self._expect(part in self.recomp.call_targets(part_end),
                     'kzdraw_part_end misses kzdraw_part')
        self._expect(light_f in part_calls, 'kzdraw_part misses light_f')

        # Verify all 34 return-site offsets in host/kzdraw.c.
        kd_rets = self.recomp.ret_offsets(kd)
        for off in (0xcc, 0xfb, 0x131, 0x140, 0x249, 0x26e, 0x275, 0x29b,
                    0x308, 0x32e, 0x37c, 0x3e9, 0x3f8, 0x42c, 0x483, 0xaab,
                    0xab9, 0xac0, 0xac7, 0xafb, 0xb36):
            self._expect(off in kd_rets,
                         f'kz_draw return offset +0x{off:x} missing')
        part_rets = self.recomp.ret_offsets(part)
        for off in (0x40, 0xe4, 0x134, 0x16c, 0x1bb, 0x1f3, 0x21c, 0x233,
                    0x24f, 0x26b, 0x2cb, 0x314):
            self._expect(off in part_rets,
                         f'kzdraw_part return offset +0x{off:x} missing')
        self._expect(0xb4 in self.recomp.ret_offsets(light_f),
                     'kzdraw_light_f +0xb4 missing')

        self.record('wii.wraps', 'kz_draw', kd, '21 return offsets verified')
        self.record('wii.wraps', 'pose', pose, 'calls kz_pose')
        self.record('wii.addresses', 'kzdraw_part', part,
                    '12 return offsets verified')
        self.record('wii.addresses', 'kzdraw_part_end', part_end,
                    'calls kzdraw_part')
        self.record('wii.addresses', 'kzdraw_light_f', light_f,
                    'called by kzdraw_part; +0xb4 verified')

        # All 17 kzdraw_fn_* direct callees of kz_draw or kzdraw_part.
        kd_fn_keys = [k for k in self.wii26['addresses']
                      if k.startswith('kzdraw_fn_')]
        for key in sorted(kd_fn_keys):
            va, _ = self._map_wii_addr_fn(key)
            self._expect(va in kd_calls or va in part_calls,
                         f'{key} ({fmt_hex(va)}) not called by kz_draw/part')
            self.record('wii.addresses', key, va,
                        'direct callee of kz_draw/kzdraw_part')

        # Data/constant addresses in kz_draw and kzdraw_part.
        kd_refs = self.recomp.mem_refs(kd)
        part_refs = self.recomp.mem_refs(part)
        slf = int(self.b25['addresses']['scene_light_factor'], 16)
        slf_refs = self.recomp.mem_refs(slf)

        # Verify pose_camera from f_100150e0 called by kz_draw.
        cam_va = None
        for callee in kd_calls:
            insns = self.recomp.insns(callee)
            if (len(insns) == 3 and insns[1][1] == 'add eax, 0x294' and
                    insns[2][1] == 'ret'):
                m = re.search(r'\[(0x10[0-9a-f]{6})\]', insns[0][1])
                if m:
                    cam_va = int(m.group(1), 16)
                    break
        self._expect(cam_va == int(self.b25['modern']['disp_scene'], 16),
                     'pose_camera != disp_scene')
        self.record('wii.addresses', 'pose_camera', cam_va,
                    'from +0x294 camera getter == disp_scene')

        # Map data globals by region delta and assert direct reference in body.
        kd_data_checks = [
            ('kzdraw_world_copy', -0x3360, kd_refs),
            ('kzdraw_view_copy', -0x3360, kd_refs),
            ('kzdraw_proj_copy', -0x3360, kd_refs),
            ('kzdraw_shine_xf', -0x3360, kd_refs),
            ('kzdraw_project_xf', -0x3360, kd_refs),
            ('kzdraw_project_off', -0x3360, kd_refs),
            ('kzdraw_world2', -0x3360, kd_refs),
            ('kzdraw_shadow_cam', -0x3360, kd_refs),
            ('kzdraw_scratch_a', -0x3360, kd_refs),
            ('kzdraw_scratch_b', -0x3360, kd_refs),
            ('kzdraw_byte_scale', -0x3000, kd_refs),
            ('kzdraw_mat_template', -0x2ff0, kd_refs),
            ('kzdraw_draws', -0x3360, kd_refs),
            ('kzdraw_flag_e8', -0x3360, kd_refs),
            ('kzdraw_in_a', -0x3360, kd_refs),
            ('kzdraw_in_b', -0x3360, kd_refs),
            ('kzdraw_in_c', -0x3360, kd_refs),
            ('kzdraw_in_d', -0x3360, kd_refs),
            ('kzdraw_in_e', -0x3360, kd_refs),
            ('kzdraw_in_f', -0x3360, kd_refs),
            ('kzdraw_in_g', -0x3360, kd_refs),
            ('kzdraw_tex_name', -0x2ff0, part_refs),
            ('kzdraw_buf_arg', -0x3360, part_refs),
            ('kzdraw_buf_mgr', -0x3360, part_refs),
            ('kzdraw_windowed', -0x3360, slf_refs),
        ]
        for key, delta, ref_set in kd_data_checks:
            va = int(self.wii26['addresses'][key], 16) + delta
            self._expect(va in ref_set,
                         f'{key} ({fmt_hex(va)}) not referenced in body')
            self.record('wii.addresses', key, va,
                        'verified reference in kz_draw/part/light_factor')

        self._check_u32(self.wii_addrs['kzdraw_byte_scale'], 0x3c000000,
                        'kzdraw_byte_scale')
        mat_tpl = self.wii_addrs['kzdraw_mat_template']
        for i in range(8):
            self._check_f32(mat_tpl + 4 * i, 0.5, f'mat_template[{i}]')
        self._check_f32(mat_tpl + 64, 10.0, 'mat_template.power')
        tex_ptr = self.pe.u32(self.wii_addrs['kzdraw_tex_name'])
        self._expect(self.pe.read(tex_ptr, 12) == b'cubemap spec',
                     'kzdraw_tex_name string mismatch')

    def verify_shadow_ground(self):
        """Verifies shadow_ground, shadow_ground_* addrs, and chars_b_double."""
        sg, _ = self._map_wii_wrap('shadow_ground')
        near, _ = self._map_wii_addr_fn('shadow_ground_near')
        dpup, _ = self._map_wii_addr_fn('shadow_ground_dpup')
        dbl, _ = self._map_wii_addr_fn('chars_b_double')

        sg_calls = self.recomp.call_targets(sg)
        self._expect(near in sg_calls and dpup in sg_calls,
                     'shadow_ground missing near/dpup calls')
        self._expect(dbl in self.recomp.call_targets(dpup),
                     'shadow_ground_dpup missing chars_b_double')
        sg_text = '\n'.join(s for _, s in self.recomp.insns(sg))
        for off in ('0x39598', '0x178', '0x17c'):
            self._expect(off in sg_text, f'shadow_ground missing offset {off}')

        self.record('wii.wraps', 'shadow_ground', sg,
                    'calls near/dpup; offsets 0x39598/0x178/0x17c verified')
        self.record('wii.addresses', 'shadow_ground_near', near,
                    'called by shadow_ground')
        self.record('wii.addresses', 'shadow_ground_dpup', dpup,
                    'called by shadow_ground')
        self.record('wii.addresses', 'chars_b_double', dbl,
                    'called by DrawPrimitiveUP wrapper')

        sg_refs = self.recomp.mem_refs(sg)
        sg_data = [
            ('shadow_ground_k_zero', -0x3000, 0x00000000),
            ('shadow_ground_k_one', -0x3000, 0x3f800000),
            ('shadow_ground_k_grid', -0x3000, 0x3e800000),
            ('shadow_ground_k_fade', -0x32d8, 0x42400000),
            ('shadow_ground_k_off', -0x3200, 0x3f000000),
            ('shadow_ground_verts', -0x35f60, None),
            ('shadow_ground_zbias', -0x35f60, None),
            ('shadow_ground_zbias_end', -0x35f60, None),
        ]
        for key, delta, bits in sg_data:
            va = int(self.wii26['addresses'][key], 16) + delta
            self._expect(va in sg_refs,
                         f'{key} ({fmt_hex(va)}) not in shadow_ground')
            if bits is not None:
                self._check_u32(va, bits, key)
            self.record('wii.addresses', key, va,
                        'verified directly in shadow_ground')
        k_off = self.wii_addrs['shadow_ground_k_off']
        self._check_u32(k_off + 4, 0x00000000, 'shadow_ground_k_off[1]')
        self._check_u32(k_off + 8, 0x3f000000, 'shadow_ground_k_off[2]')

    def verify_chars_env_and_chars_b(self):
        """Verifies HAVE_CHARS_ENV (builds.json) and all chars_b_* addrs."""
        cd = int(self.b25['addresses']['scene_char_draw'], 16)
        cd_refs = self.recomp.mem_refs(cd)
        sil_b, _ = self._map_wii_addr_fn('chars_b_sil_begin')
        sil_e, _ = self._map_wii_addr_fn('chars_b_sil_end')
        self.record('wii.addresses', 'chars_b_sil_begin', sil_b,
                    'shape-matched + refs scene_shadow_mode')
        self.record('wii.addresses', 'chars_b_sil_end', sil_e,
                    'shape-matched + refs scene_shadow_mode')
        sil_refs = self.recomp.mem_refs(sil_b)
        self._expect(int(self.b25['addresses']['scene_shadow_mode'], 16) in
                     sil_refs, 'sil_begin misses scene_shadow_mode')

        # HAVE_CHARS_ENV (compare against 2025-12-26 with -0x40 shift + cd).
        for key in CHARS_ENV_ADDRS:
            va = int(self.b25_12['addresses'][key], 16) - 0x40
            self._expect(va in cd_refs,
                         f'{key} ({fmt_hex(va)}) not in scene_char_draw')
            self.record('builds.addresses', key, va,
                        'verified in scene_char_draw (2025-12-26 - 0x40)')
        self._expect(
            self.builds_addrs['scene_env_normal'] ==
            int(self.b25['addresses']['scene_env_tex'], 16),
            'scene_env_normal != scene_env_tex')

        # Remaining chars_b_* in wii.json.
        shine_refs = self.recomp.mem_refs(
            self.wii_addrs['kzdraw_fn_10026020'])
        chars_b_checks = [
            ('chars_b_color', -0x2ff0, cd_refs),
            ('chars_b_draws', -0x3360, cd_refs),
            ('chars_b_env_xf', -0x3360, cd_refs),
            ('chars_b_light_copy', -0x3360, cd_refs),
            ('chars_b_prims', -0x3360, cd_refs),
            ('chars_b_project', -0x3360, cd_refs),
            ('chars_b_reflect_tex', -0x3360, cd_refs),
            ('chars_b_reflect_xf', -0x3360, cd_refs),
            ('chars_b_skin_counts', -0x3360, cd_refs),
            ('chars_b_skin_desc', -0x3360, cd_refs),
            ('chars_b_skin_palette', -0x3360, cd_refs),
            ('chars_b_skin_weighted', -0x3360, cd_refs),
            ('chars_b_tex0', -0x3360, cd_refs),
            ('chars_b_tex1', -0x3360, cd_refs),
            ('chars_b_shadow_dist', -0x3360, sil_refs),
            ('chars_b_shadow_far', -0x3000, sil_refs),
            ('chars_b_shine_tex', -0x3360, shine_refs),
        ]
        for key, delta, ref_set in chars_b_checks:
            va = int(self.wii26['addresses'][key], 16) + delta
            self._expect(va in ref_set,
                         f'{key} ({fmt_hex(va)}) not referenced')
            self.record('wii.addresses', key, va,
                        'verified in char draw/sil/shine')
        self._check_u32(self.wii_addrs['chars_b_color'], 0x80808080,
                        'chars_b_color')
        self._check_u32(self.wii_addrs['chars_b_shadow_far'], 0x40800000,
                        'chars_b_shadow_far')

        # streams/strides/vs sit in the D3D stream-cache helpers before
        # geometry_parent (f_1002efe0).
        for key in ('chars_b_streams', 'chars_b_strides', 'chars_b_vs'):
            va = int(self.wii26['addresses'][key], 16) - 0x3360
            hits = self.recomp.search_addr_refs(va)
            self._expect(any(0x1002ef00 <= a < 0x1002efe0 for a, _ in hits),
                         f'{key} ({fmt_hex(va)}) not in stream-cache helpers')
            self.record('wii.addresses', key, va,
                        'verified in stream-cache helpers (0x1002ef40..fd4)')

    def verify_texload_and_texcache(self):
        """Verifies texload and texcache wraps + d3dx_fpu_cw for builds.json."""
        rgb, _ = self._map_builds_wrap('dxt_encode_rgb')
        bc2, _ = self._map_builds_wrap('dxt_encode_bc2')
        nmap, _ = self._map_builds_wrap('tex_normal_map')
        load_surf, _ = self._map_builds_wrap('d3dx_load_surface')

        self._expect(rgb in self.recomp.call_targets(bc2),
                     'dxt_encode_bc2 does not call dxt_encode_rgb')
        # FPU CW helper called by both rgb and bc2.
        fpu_helper = self.recomp.calls_in(bc2)[0][1]
        self._expect(fpu_helper in self.recomp.call_targets(rgb),
                     'fpu_helper not called by dxt_encode_rgb')
        fpu_cw = self._find_ref_by_pattern(
            fpu_helper, r'mov dword ptr \[(0x10[0-9a-f]{6})\], eax',
            'd3dx_fpu_cw')
        self._expect(fpu_cw in self.recomp.mem_refs(rgb) and
                     fpu_cw in self.recomp.mem_refs(bc2),
                     'd3dx_fpu_cw not read by rgb and bc2')

        # Verify key encoder constants in rgb and bc2.
        rgb_u32s = {self.pe.u32(v) for v in self.recomp.mem_refs(rgb)
                    if v < 0x10350000}
        for want in (0x3f000000, 0x41f80000, 0x3d042108, 0x427c0000,
                     0x3c820821, 0x3ee00000, 0x3e400000, 0x3ea00000):
            self._expect(want in rgb_u32s,
                         f'dxt_encode_rgb missing const {want:#010x}')
        bc2_u32s = {self.pe.u32(v) for v in self.recomp.mem_refs(bc2)
                    if v < 0x10350000}
        for want in (0x41700000, 0x3d888889):
            self._expect(want in bc2_u32s,
                         f'dxt_encode_bc2 missing const {want:#010x}')

        # Verify tex_normal_map.
        nm_insns = [s for _, s in self.recomp.insns(nmap)]
        self._expect('movsx eax, word ptr [ecx + 0x34]' in nm_insns and
                     'movsx edi, word ptr [ecx + 0x36]' in nm_insns and
                     nm_insns[-1] == 'ret 8',
                     'tex_normal_map signature mismatch')
        nm_u32s = {self.pe.u32(v) for v in self.recomp.mem_refs(nmap)
                   if v < 0x10350000}
        self._expect(0x42fe0000 in nm_u32s and 0xc37f0000 in nm_u32s,
                     'tex_normal_map constants (127/-255) mismatch')

        # Verify d3dx_load_surface.
        ls_insns = [s for _, s in self.recomp.insns(load_surf)]
        self._expect(any('0x8876086c' in s for s in ls_insns) and
                     any('0x80004' in s for s in ls_insns) and
                     ls_insns[-1] == 'ret 0x28',
                     'd3dx_load_surface signature mismatch')

        self.record('builds.wraps', 'dxt_encode_rgb', rgb,
                    'BC1 encoder constants + fpu_helper verified')
        self.record('builds.wraps', 'dxt_encode_bc2', bc2,
                    'BC2 alpha + calls dxt_encode_rgb verified')
        self.record('builds.wraps', 'tex_normal_map', nmap,
                    '+0x34/+0x36 + 127/-255 + ret 8 verified')
        self.record('builds.wraps', 'd3dx_load_surface', load_surf,
                    'D3DERR_INVALIDCALL + 0x80004 + ret 0x28 verified')
        self.record('builds.addresses', 'd3dx_fpu_cw', fpu_cw,
                    f'written by f_{fpu_helper:08x}, read by rgb & bc2')

    def verify_remaining_wii(self):
        """Verifies remaining wii.json wraps, hooks, section & data addrs."""
        # PE section boundaries straight from FFXiMain.unpacked.dll.
        pe_map = {
            'image_text': self.pe.section_va('.text'),
            'image_rdata': self.pe.section_va('.rdata'),
            'image_data': self.pe.section_va('.data'),
            'image_data1': self.pe.section_va('.data1'),
            'image_end': self.pe.base + self.pe.image_size,
        }
        for key, va in pe_map.items():
            self.record('wii.addresses', key, va, 'PE header of unpacked DLL')

        # Remaining wraps (dispobj_* and fx_*).
        for key in sorted(self.wii26['wraps']):
            if key in self.wii_wraps:
                continue
            va, nb = self._map_wii_wrap(key)
            self._expect(nb == 16, f'wrap.{key}: neighborhood {nb}/16')
            self.record('wii.wraps', key, va,
                        'exact shape + 16/16 neighborhood match')

        # res_destroy function address.
        res_dest, nb = self._map_wii_addr_fn('res_destroy')
        self._expect(nb == 16, f'res_destroy nb={nb}')
        self.record('wii.addresses', 'res_destroy', res_dest,
                    'exact shape + 16/16 neighborhood match')

        # All remaining hooks in wii.json.
        hook_patterns = {
            'chars_cap': r'^mov dword ptr \[0x10[0-9a-f]{6}\], 0$',
            'data_heap': r'^push ecx$',
            'evict_none': r'^xor al, al$',
            'heap_alloc': r'^mov eax, dword ptr \[esp \+ 4\]$',
            'heap_error': r'^mov eax, dword ptr \[esp \+ 4\]$',
            'heap_free': r'^mov eax, dword ptr \[esp \+ 4\]$',
            'heap_freed': r'^ret$',
            'magic_skip': r'^test al, al$',
            'mcb_visit': r'^lea ecx, \[esi \+ 0x20\]$',
            'mcb_visit_next': r'^cmp esi, ebp$',
            'opens_gate': r'^test al, al$',
            'ps2_frame': r'^call 0x10[0-9a-f]{6}$',
            'res_subref': r'^pop edi$',
        }
        hook_owners = {}
        for key, pat in hook_patterns.items():
            va26 = int(self.wii26['hooks'][key], 16)
            va25, owner25, nb = self.aligner.match_code_site(va26)
            self._expect(va25 is not None and nb == 16,
                         f'hook.{key}: bad match (nb={nb})')
            _, insn = self.recomp.insn_at(owner25, va25)
            self._expect(insn is not None and re.search(pat, insn),
                         f'hook.{key}: insn {insn!r} != {pat!r}')
            hook_owners[key] = owner25
            self.record('wii.hooks', key, va25,
                        f'in f_{owner25:08x}; insn `{insn}`')

        # 5 non-entry return addresses in wii.json.
        ret_checks = [
            ('dancer_draw_ret', r'^call dword ptr \[edx \+ 0x118\]$'),
            ('fx_foot_ret',
             f'^call {fmt_hex(self.wii_wraps["fx_generate"])}$'),
            ('fx_spawn_ret1',
             f'^call {fmt_hex(self.wii_wraps["fx_generate"])}$'),
            ('fx_spawn_ret2',
             f'^call {fmt_hex(self.wii_wraps["fx_generate"])}$'),
            ('pose_hidden_ret',
             f'^call {fmt_hex(self.wii_wraps["pose"])}$'),
        ]
        for key, prev_pat in ret_checks:
            va26 = int(self.wii26['addresses'][key], 16)
            va25, owner25, nb = self.aligner.match_code_site(va26)
            self._expect(va25 is not None and nb == 16,
                         f'addr.{key}: bad match')
            idx, _ = self.recomp.insn_at(owner25, va25)
            self._expect(idx is not None and idx > 0, f'addr.{key}: not insn')
            prev_insn = self.recomp.insns(owner25)[idx - 1][1]
            self._expect(re.search(prev_pat, prev_insn),
                         f'addr.{key}: prev `{prev_insn}` != {prev_pat!r}')
            self.record('wii.addresses', key, va25,
                        f'return site after `{prev_insn}` in f_{owner25:08x}')

        # Remaining data globals verified directly in their referencing funcs.
        fn_refs = {
            'dispobj_cap': self.recomp.mem_refs(self.wii_wraps['dispobj_cap']),
            'dispobj_new': self.recomp.mem_refs(self.wii_wraps['dispobj_new']),
            'dispobj_origin': self.recomp.mem_refs(
                self.wii_wraps['dispobj_origin']),
            'dispobj_put': self.recomp.mem_refs(self.wii_wraps['dispobj_put']),
            'heap_alloc': self.recomp.mem_refs(hook_owners['heap_alloc']),
            'evict_none': self.recomp.mem_refs(hook_owners['evict_none']),
            'opens_gate': self.recomp.mem_refs(hook_owners['opens_gate']),
            'chars_cap': self.recomp.mem_refs(hook_owners['chars_cap']),
            'zone_draw': self.recomp.mem_refs(
                int(self.b25['addresses']['scene_zone_draw'], 16)),
        }
        rem_data = [
            ('dispobj_cap_cfg', -0x2ff0, fn_refs['dispobj_cap']),
            ('dispobj_zone130', -0x3420, fn_refs['dispobj_cap']),
            ('dispobj_org_x', -0x3420, fn_refs['dispobj_origin']),
            ('dispobj_org_z', -0x3420, fn_refs['dispobj_origin']),
            ('dispobj_count', -0x3420, fn_refs['dispobj_put']),
            ('dispbuff', -0x3420, fn_refs['dispobj_put']),
            ('actor_table', -0x3420, fn_refs['dispobj_put']),
            ('actor_list', -0x3360, fn_refs['chars_cap']),
            ('chars_drawn', -0x3420, fn_refs['chars_cap']),
            ('heap_ranges', -0x3360, fn_refs['heap_alloc']),
            ('mcb_nop_vt', -0x3000, fn_refs['heap_alloc']),
            ('res_list', -0x3360, fn_refs['evict_none']),
            ('res_pool', -0x3360, fn_refs['opens_gate']),
            ('res_tasks', -0x3360, fn_refs['opens_gate']),
            ('load_inflight', -0x3360, fn_refs['opens_gate']),
            ('ref_player', -0x3360, fn_refs['dispobj_new']),
            ('zone_sun_copy', -0x35f60, fn_refs['zone_draw']),
        ]
        for key, delta, ref_set in rem_data:
            va = int(self.wii26['addresses'][key], 16) + delta
            self._expect(va in ref_set,
                         f'{key} ({fmt_hex(va)}) not in expected function')
            self.record('wii.addresses', key, va,
                        'verified directly in referencing function')

        # Extra byte/value checks on dispobj_cap_cfg, mcb_nop_vt, ref_target,
        # fx_full, mouse_cursor.
        self._check_u32(self.wii_addrs['dispobj_cap_cfg'], 50,
                        'dispobj_cap_cfg')
        nop_fn = self.pe.u32(self.wii_addrs['mcb_nop_vt'] + 4)
        self._expect(self.pe.read(nop_fn, 3) == b'\xc2\x04\x00',
                     'mcb_nop_vt[1] is not ret 4')
        self.record('wii.addresses', 'ref_target',
                    self.wii_addrs['calclight_target'],
                    'alias of calclight_target')

        fx_full = int(self.wii26['addresses']['fx_full'], 16) - 0x3420
        fx_hits = self.recomp.search_addr_refs(fx_full)
        self._expect(
            any('byte ptr' in s for _, s in fx_hits),
            f'fx_full ({fmt_hex(fx_full)}) not accessed as byte flag')
        self.record('wii.addresses', 'fx_full', fx_full,
                    f'byte flag accessed at {len(fx_hits)} sites')

        mc = int(self.wii26['addresses']['mouse_cursor'], 16) - 0x3428
        mc_hits = self.recomp.search_addr_refs(mc)
        self._expect(len(mc_hits) > 50, 'mouse_cursor ref count too low')
        self.record('wii.addresses', 'mouse_cursor', mc,
                    f'cursor pointer accessed at {len(mc_hits)} sites (+4/+8)')

    def run(self):
        """Runs every verification group and asserts 100% coverage."""
        groups = (
            self.verify_mathfast_and_ftol,
            self.verify_kzpose,
            self.verify_calclight,
            self.verify_envfast,
            self.verify_uifast,
            self.verify_uipkt,
            self.verify_kzdraw,
            self.verify_shadow_ground,
            self.verify_chars_env_and_chars_b,
            self.verify_texload_and_texcache,
            self.verify_remaining_wii,
        )
        for fn in groups:
            fn()

        # Ensure zero missing keys vs wii.json 2026-11-02 and builds additions.
        for key in sorted(self.wii26['addresses']):
            if key not in self.wii_addrs:
                self.fail('wii.addresses', key, 'not verified')
        for key in sorted(self.wii26['hooks']):
            if key not in self.wii_hooks:
                self.fail('wii.hooks', key, 'not verified')
        for key in sorted(self.wii26['wraps']):
            if key not in self.wii_wraps:
                self.fail('wii.wraps', key, 'not verified')
        for key in TEX_WRAPS:
            if key not in self.builds_wraps:
                self.fail('builds.wraps', key, 'not verified')
        for key in ('d3dx_fpu_cw',) + CHARS_ENV_ADDRS:
            if key not in self.builds_addrs:
                self.fail('builds.addresses', key, 'not verified')
        self.verify_alias_invariants()

    def verify_alias_invariants(self):
        """Asserts every alias pair in 2026-11-02 holds in 2025-11-12."""
        flat26, flat25 = {}, {}
        for sec, src25 in (('addresses', self.wii_addrs),
                           ('hooks', self.wii_hooks),
                           ('wraps', self.wii_wraps)):
            for k, v in self.wii26[sec].items():
                flat26[f'wii.{sec}.{k}'] = int(v, 16)
                flat25[f'wii.{sec}.{k}'] = src25[k]
        flat26['builds.addresses.d3dx_fpu_cw'] = int(
            self.b26['addresses']['d3dx_fpu_cw'], 16)
        flat25['builds.addresses.d3dx_fpu_cw'] = (
            self.builds_addrs['d3dx_fpu_cw'])
        for k in TEX_WRAPS:
            flat26[f'builds.wraps.{k}'] = int(self.b26['wraps'][k], 16)
            flat25[f'builds.wraps.{k}'] = self.builds_wraps[k]
        for sec in ('addresses', 'hooks', 'wraps', 'modern', 'crt'):
            d25, d26 = self.b25.get(sec, {}), self.b26.get(sec, {})
            for k in set(d25) & set(d26):
                flat26[f'anchor.{sec}.{k}'] = int(d26[k], 16)
                flat25[f'anchor.{sec}.{k}'] = int(d25[k], 16)
        keys = sorted(flat26)
        for i, k1 in enumerate(keys):
            for k2 in keys[i + 1:]:
                eq26 = flat26[k1] == flat26[k2]
                eq25 = flat25[k1] == flat25[k2]
                self._expect(
                    eq26 == eq25,
                    f'alias invariant failed: {k1} vs {k2}: '
                    f'2026=({fmt_hex(flat26[k1])}, {fmt_hex(flat26[k2])}) '
                    f'2025=({fmt_hex(flat25[k1])}, {fmt_hex(flat25[k2])})')

        # Strict order monotonicity across all 2026 -> 2025 mapped pairs.
        ordered = sorted((flat26[k], flat25[k], k) for k in keys)
        for i in range(len(ordered) - 1):
            a26, a25, ka = ordered[i]
            b26, b25, kb = ordered[i + 1]
            if a26 < b26:
                self._expect(
                    a25 < b25,
                    f'order inversion: {ka} ({fmt_hex(a26)}->{fmt_hex(a25)}) '
                    f'vs {kb} ({fmt_hex(b26)}->{fmt_hex(b25)})')


def build_subsystem_summary(v):
    """Groups verified entries by subsystem and tier."""
    specs = [
        ('kz_pose', 1, ['kz_pose'], [],
         [k for k in sorted(v.wii_addrs) if k.startswith('kz_')]),
        ('calc_light', 1, ['calc_light'], [],
         [k for k in sorted(v.wii_addrs) if k.startswith('calclight_')]),
        ('envfast', 1, ['env_clip', 'env_dist', 'env_fog', 'env_light'], [],
         [k for k in sorted(v.wii_addrs) if k.startswith('env_')]),
        ('mathfast', 1,
         ['mat_mul', 'mat_rot_x', 'mat_rot_y', 'mat_rot_z', 'vec_xform'],
         [], []),
        ('ftol', 1, ['ftol'], [], []),
        ('uifast', 1, ['km_proc', 'name2_line'], ['name2_draw'],
         [k for k in sorted(v.wii_addrs)
          if k.startswith(('km_', 'name2_'))]),
        ('uipkt', 1,
         ['ui_build', 'ui_build2', 'ui_glyph', 'ui_scaled', 'ui_sprite'], [],
         ['ui_rect'] +
         [k for k in sorted(v.wii_addrs) if k.startswith('uipkt_')]),
        ('kz_draw', 1, ['kz_draw', 'pose'], [],
         ['pose_camera'] +
         [k for k in sorted(v.wii_addrs) if k.startswith('kzdraw_')]),
        ('shadow_ground', 2, ['shadow_ground'], [],
         [k for k in sorted(v.wii_addrs)
          if k.startswith('shadow_ground_')]),
        ('chars_env', 2, [], [], list(CHARS_ENV_ADDRS)),
        ('texload_texcache', 2, list(TEX_WRAPS), [], ['d3dx_fpu_cw']),
        ('chars_b', 2, [], [],
         [k for k in sorted(v.wii_addrs) if k.startswith('chars_b_')]),
    ]
    used_w = set()
    used_h = set()
    used_a = set()
    out = {}
    for name, tier, wraps, hooks, addrs in specs:
        target = 'builds.json' if name in ('chars_env', 'texload_texcache') \
            else 'wii.json'
        w_src = v.builds_wraps if target == 'builds.json' else v.wii_wraps
        a_src = v.builds_addrs if target == 'builds.json' else v.wii_addrs
        if target == 'wii.json':
            used_w.update(wraps)
            used_h.update(hooks)
            used_a.update(addrs)
        out[name] = {
            'tier': tier,
            'target': target,
            'verified_count': len(wraps) + len(hooks) + len(addrs),
            'wraps': {k: fmt_hex(w_src[k]) for k in wraps if k in w_src},
            'hooks': {k: fmt_hex(v.wii_hooks[k]) for k in hooks
                      if k in v.wii_hooks},
            'addresses': {k: fmt_hex(a_src[k]) for k in addrs if k in a_src},
        }
    rem_w = sorted(k for k in v.wii_wraps if k not in used_w)
    rem_h = sorted(k for k in v.wii_hooks if k not in used_h)
    rem_a = sorted(k for k in v.wii_addrs if k not in used_a)
    out['wii_other'] = {
        'tier': 3,
        'target': 'wii.json',
        'verified_count': len(rem_w) + len(rem_h) + len(rem_a),
        'wraps': {k: fmt_hex(v.wii_wraps[k]) for k in rem_w},
        'hooks': {k: fmt_hex(v.wii_hooks[k]) for k in rem_h},
        'addresses': {k: fmt_hex(v.wii_addrs[k]) for k in rem_a},
    }
    return out


def main():
    """CLI entry point."""
    parser = argparse.ArgumentParser(
        description='Map and verify 2025-11-12 fast-path addresses.')
    parser.add_argument(
        '--out', default=DEFAULT_OUT,
        help='Output JSON path (default: recomp/meta/fastpaths_2025_11_12.json)'
    )
    parser.add_argument(
        '--check-only', action='store_true',
        help='Verify without writing output JSON.')
    args = parser.parse_args()

    with open(META_2025, 'r', encoding='utf-8') as f:
        meta25 = json.load(f)
    with open(META_2026, 'r', encoding='utf-8') as f:
        meta26 = json.load(f)
    with open(WII_JSON, 'r', encoding='utf-8') as f:
        wii26 = json.load(f)['builds']['2026-11-02']
    with open(BUILDS_JSON, 'r', encoding='utf-8') as f:
        builds = json.load(f)['builds']

    pe = PeImage(DLL_2025)
    recomp = RecompIndex(FUNCS_GLOB)
    aligner = MetaAligner(meta26, meta25, builds)
    verifier = Verifier(aligner, recomp, pe, wii26, builds)
    verifier.run()

    subsystems = build_subsystem_summary(verifier)
    total = (len(verifier.wii_addrs) + len(verifier.wii_hooks) +
             len(verifier.wii_wraps) + len(verifier.builds_addrs) +
             len(verifier.builds_wraps))

    doc = {
        'format': 'xi-on-anything fastpaths 1',
        'build': '2025-11-12',
        'source_build': '2026-11-02',
        'comment': (
            'Verified 2025-11-12 addresses, hooks, and wraps ready to merge '
            'into recomp/meta/wii.json and recomp/meta/builds.json. '
            'Generated and checked against generated/all/funcs_*.c and '
            'generated/FFXiMain.unpacked.dll by '
            'tools/version/map_fastpaths_2025.py.'
        ),
        'wii_json_entry': {
            'addresses': {k: fmt_hex(v)
                          for k, v in sorted(verifier.wii_addrs.items())},
            'hooks': {k: fmt_hex(v)
                      for k, v in sorted(verifier.wii_hooks.items())},
            'wraps': {k: fmt_hex(v)
                      for k, v in sorted(verifier.wii_wraps.items())},
        },
        'builds_json_additions': {
            'addresses': {k: fmt_hex(v)
                          for k, v in sorted(verifier.builds_addrs.items())},
            'wraps': {k: fmt_hex(v)
                      for k, v in sorted(verifier.builds_wraps.items())},
        },
        'struct_offset_notes': verifier.struct_notes,
        'subsystems': subsystems,
        'unverified': verifier.unverified,
    }

    for name, info in subsystems.items():
        print(f"  [T{info['tier']}] {name:18s} ({info['target']:11s}): "
              f"{info['verified_count']:3d} verified "
              f"(wraps={len(info['wraps'])}, hooks={len(info['hooks'])}, "
              f"addrs={len(info['addresses'])})")
    print(f'Total verified: {total} '
          f'(wii.json: {len(verifier.wii_addrs)} addrs, '
          f'{len(verifier.wii_hooks)} hooks, {len(verifier.wii_wraps)} wraps; '
          f'builds.json: {len(verifier.builds_addrs)} addrs, '
          f'{len(verifier.builds_wraps)} wraps)')
    print(f'Unverified: {len(verifier.unverified)}')

    if verifier.unverified:
        for item in verifier.unverified:
            print(f"  UNVERIFIED {item['item']}: {item['reason']}",
                  file=sys.stderr)
        sys.exit(1)

    if not args.check_only:
        with open(args.out, 'w', encoding='utf-8') as f:
            json.dump(doc, f, indent=2)
            f.write('\n')
        print(f'Wrote {args.out}')


if __name__ == '__main__':
    main()
