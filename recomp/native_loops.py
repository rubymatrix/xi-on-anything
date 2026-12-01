"""Finds hot game loops that have a native version in the runtime.

The native versions live in runtime/native_skin.h. A loop is matched by a
run of the image's bytes ending at the loop's exit, with its address
constants (the image's relocations) masked. A game version that moved the
loop or its globals still matches. One that changed the code does not, and
keeps the translation.

The translation calls the native version right after the run's first
instruction, the last one before the loop's head. If the native version
ran the loop, the function goes on at the exit with the registers it gives
back. It declines at the x87's 24-bit precision. With FFXI_SKIN_CHECK=1 it
only computes, the translated loop runs, and the exit compares the two.

On with XI_TRANSLATE_FAST=1 (the Switch's build sets it),
XI_TRANSLATE_WII=1 or XI_NATIVE_LOOPS=1. XI_NATIVE_LOOPS=0 leaves all loops
to the translation.
"""
import hashlib
import os

ON = os.environ.get('XI_NATIVE_LOOPS', os.environ.get(
    'XI_TRANSLATE_FAST', os.environ.get('XI_TRANSLATE_WII', '0'))) == '1'

# FFXiMain's two-bone skinning loop: 0x1002f273-0x1002f7a1 in 2025-12-26,
# inside f_1002efe0. It is 4% of the game thread on the Switch in a crowd.
# Its globals are the matrix table's pointer and the index and count words.
LOOPS = [
    dict(fn='rt_skin_two_bone', length=1326,
         sha256='2b70b0314b5758d2e4da33b235bfc007754e3de411976a47c0342fccc9145c1c',
         relocs=(0xe0, 0x187, 0x22e, 0x2f0, 0x312, 0x3b5, 0x45a, 0x51a),
         globals=dict(mtx=0xe0, idx=0x2f0, cnt=0x51a),
         check='rt_skin_two_bone_check'),
]


def masked(ctx, at, loop):
    """Returns the bytes at `at` with relocations zeroed.

    Returns None when the relocations are not where the loop has them.
    """
    n = loop['length']
    code = bytearray(ctx.read(at, n))
    rel = sorted(a - at for a in ctx.relocs if at <= a < at + n)
    if tuple(rel) != loop['relocs']:
        return None
    for r in rel:
        code[r:r + 4] = b'\0\0\0\0'
    return bytes(code)


def sites(ctx):
    """Returns {first instruction: (loop, exit, globals' addresses)}.

    Computed once per translation.
    """
    if getattr(ctx, 'native_loops', None) is not None:
        return ctx.native_loops
    found = {}
    if ON:
        image = bytes(ctx.image)
        for loop in LOOPS:
            n = loop['length']
            for fn, ranges in ctx.functions.items():
                for lo, hi in ranges:
                    # Cheap first test: find the loop's first instruction,
                    # mov [esp+0x3c], edx, in this range.
                    start = lo - ctx.base
                    i = image.find(b'\x89\x54\x24\x3c', start, hi - ctx.base)
                    while i >= 0:
                        at = ctx.base + i
                        if at + n <= hi:
                            code = masked(ctx, at, loop)
                            if code is not None and hashlib.sha256(code).hexdigest() == loop['sha256']:
                                g = {k: int.from_bytes(ctx.read(at + off, 4), 'little')
                                     for k, off in loop['globals'].items()}
                                found[at] = (loop, at + n, g)
                        i = image.find(b'\x89\x54\x24\x3c', i + 1, hi - ctx.base)
    ctx.native_loops = found
    return found


def call(loop, exit_, g):
    """Returns the statements after the loop's first instruction."""
    return ['{ RtSkinOut o = %s(RT_GB, eax, ecx, edx, ebx, esp, ebp, esi, g->fcw, 0x%08Xu + RD, 0x%08Xu + RD, '
            '0x%08Xu + RD);' % (loop['fn'], g['mtx'], g['idx'], g['cnt']),
            '  if (o.ok) { eax = o.eax; ecx = o.ecx; edx = o.edx; ebx = o.ebx; ebp = o.ebp; esi = o.esi; '
            'cf = 0; zf = 1; sf = 0; of = 0; pf = 1; af = 0; goto L_%08x; } }' % exit_]


def at_exit(loop):
    """Returns the statement before the instruction at the loop's exit."""
    return 'if (rt_native_check > 0) %s(RT_GB);' % loop['check']
