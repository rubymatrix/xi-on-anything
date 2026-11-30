# The manual verdicts, per module and per retail build. Imported by Discover2.py, Switches.py
# and BogusCheck.py (Jython), and read by tools/version/newbuild.py
# (CPython). Keep it plain data with no Ghidra imports at module level.
#
# A build is found by the PE TimeDateStamp of the imported image, which the
# unpacker keeps from the retail DLL. The module is found by the image's
# name (FFXiMain.unpacked.dll -> 'ffximain', FFXi.unpacked.dll -> 'ffxi').
#
# A new build starts from the previous build's verdicts, carried over with
# `tools/version/newbuild.py carry`. It maps each old address by a byte
# window around it, with relocated dwords wildcarded, that must match once
# in the new .text. Conflicts, BogusCheck and SwitchAudit then report
# anything the carried lists miss. See recomp/discovery/notes/.
BUILDS = {
    # FFXiMain.dll
    0x6a7297f5: '2026-08-22',
    0x6a995428: '2026-09-03',
    0x694e5965: '2025-12-26',
    0x69144fb9: '2025-11-12',
    # FFXi.dll
    0x6a7297e3: '2026-08-22',
    0x6a995417: '2026-09-03',
    0x694e5955: '2025-12-26',
    0x69144fa8: '2025-11-12',
    0x6ac37846: '2026-10-05',  # FFXiMain.dll
    0x4b9fcd53: '2010-03-16',  # FFXiMain.dll
    0x4b9fcd7a: '2010-03-16',  # FFXi.dll
    0x4a55f863: '2009-07-09',  # FFXiMain.dll
    0x4a55f89d: '2009-07-09',  # FFXi.dll
}

# NOT_CODE: false function starts (data records decoded as code, or aligned starts inside a real
# instruction). REDECODE: the real decode points those false starts were hiding.
# SWITCHES: switches whose case count cannot be read from a guard in their own function.
VERDICTS = {
    # 2025-11-12: a private-server install. There was no earlier build to
    # carry from, so its verdicts come from this build's own gate reports.
    ('ffximain', '2025-11-12'): {
        'NOT_CODE': [0x10007670,                          # 21-case table of the switch at 0x100063fc, after a ret
                     0x100f4290,                          # 4-entry jump table after `ret; nop` (0x100f41b7, ...)
                     0x1015c1c0,                          # 4-entry jump table after a ret (0x1015c148, ...)
                     0x1015a8c0,                          # inside `mov [edi+0xccc],esi` at 0x1015a8bd
                     0x1030cd80, 0x1030cdf0,              # 16-byte records {ptr, int, flags, 0} in .text
                     0x1030ed40],                         # inside an 11-byte `mov eax,[0x1045487c]; jmp [eax+off]` stub
        'REDECODE': [0x1015a8bd, 0x1030ed38],
        'SWITCHES': {
            0x100063fc: 21,  # cmp ecx,0xa / ja ; add ecx,0xa: ecx in -10..10 (64-bit compare above)
            0x10006fe1: 11,  # cmp edx,-5 / jb ; cmp edx,5 / ja ; add edx,5
            0x1022014d: 9,   # ecx = byte [ebx+0x10220380]; 9 entries, then the index bytes
            0x102a5118: 4,   # ecx = arg [esp+0x38]; entry 4 is 0x90909090 padding
        },
    },
    ('ffxi', '2025-11-12'): {'NOT_CODE': [0x100067d0],  # inside the 11-byte stub at 0x100067c8 (jmp [eax+0xe90])
                             'REDECODE': [0x100067c8], 'SWITCHES': {}},
    ('ffximain', '2026-08-22'): {
        'NOT_CODE': [0x1030df80, 0x1030ef80, 0x1030eff0,  # 16-byte records {ptr, int, flags} in .text
                     0x10310f40,                          # inside an 11-byte `mov eax,[g]; jmp [eax+off]` stub
                     0x1030fdd0,                          # inside the 6-byte import-thunk run
                     0x1015bef0, 0x101aec18],             # inside `mov [edi+0xccc],esi` etc.
        'REDECODE': [0x1015beed, 0x101aec17, 0x10310f38],
        'SWITCHES': {
            0x1022222d: 9,   # jmp [ecx*4+0x1022243c], ecx = byte [ebx+0x10222460]; the index table starts at entry 9
            0x102a72e8: 4,   # jmp [ecx*4+0x102a769c], ecx = arg [esp+0x38]; entry 4 is 0x90909090 padding
            # Signed two-sided guards (cmp r,-N / jb ; cmp r,N / ja ; add r,N) that both Ghidra and the
            # one-cmp reader under-count.
            0x10006412: 21,  # ecx in -10..10; table ends at the next table 0x100077dc
            0x10006ff7: 11,  # edx in -5..5; entry 11 is padding
            0x102bad09: 6,   # cmp edx,5 / ja; Ghidra attached 1 case
        },
    },
    # The same sites in the 2026-09-03 build. At 0x1015bee0 the instruction
    # is `mov [edi+0x14cc],esi`, still with a 0xcc byte right before the
    # aligned address. Three false starts are new in this build
    # (Conflicts.py):
    #   0x100657d0: inside `mov eax,0x10353b90` at 0x100657ce, its 0x90
    #     read as padding.
    #   0x100f46b0: a 4-entry switch table after a nop.
    #   0x1015d7e0: a jump table into the function before it, right after
    #     its ret.
    ('ffximain', '2026-09-03'): {
        'NOT_CODE': [0x1030df40, 0x1030ef40, 0x1030efb0, 0x10310f00, 0x1030fd90, 0x1015bee0, 0x101aec08,
                     0x100657d0, 0x100f46b0, 0x1015d7e0],
        'REDECODE': [0x1015bedd, 0x101aec07, 0x10310ef8, 0x100657ce],
        'SWITCHES': {0x1022221d: 9, 0x102a72d8: 4, 0x10006412: 21, 0x10006ff7: 11, 0x102bacf9: 6},
    },
    # FFXi.dll has 672 11-byte stubs `mov eax,[0x10018b40]; jmp [eax+off]`
    # (0x100057a0-0x10007480), most never referenced. A displacement byte
    # 0x90 (`jmp [eax+0xe90]`) read as nop padding made the aligned-start
    # heuristic start a function mid-stub. Its .text is byte-identical in
    # all three builds.
    ('ffxi', '2026-08-22'): {'NOT_CODE': [0x100067d0], 'REDECODE': [0x100067c8], 'SWITCHES': {}},
    ('ffxi', '2026-09-03'): {'NOT_CODE': [0x100067d0], 'REDECODE': [0x100067c8], 'SWITCHES': {}},
    # 2025-12-26 is older than the two builds above. Carried over from
    # 2026-09-03; the 2026-08-22 carry lands on the same addresses.
    #   0x1015ac10: inside `mov [edi+0xccc],esi` at 0x1015ac0d, as in
    #     2026-08-22.
    #   0x1015c510: a 4-entry jump table into the function before it, right
    #     after its ret.
    #   0x100f42a0: the 4-entry switch table after a nop.
    #   2026-09-03's 0x100657d0 pair is dropped. Here the instruction is
    #     `mov eax,0x10351ba0` at 0x100655de, with no 0x90 byte.
    #   0x10007670 (new, Conflicts.py): the 21-case table of
    #     `jmp [ecx*4+0x10007670]` at 0x100063fc, right after a ret, taken
    #     as a function. Its first byte 0xc0 decodes as shl. In 2026-09-03
    #     it was 0xd6 (salc), which the after-ret check rejects.
    ('ffximain', '2025-12-26'): {
        'NOT_CODE': [0x1030c500, 0x1030d500, 0x1030d570, 0x1030f4c0, 0x1030e350, 0x1015ac10, 0x101ad368,
                     0x100f42a0, 0x1015c510, 0x10007670],
        'REDECODE': [0x1015ac0d, 0x101ad367, 0x1030f4b8],
        'SWITCHES': {0x100063fc: 21, 0x10006fe1: 11, 0x102208dd: 9, 0x102a5888: 4, 0x102b92a9: 6},
    },
    ('ffxi', '2025-12-26'): {'NOT_CODE': [0x100067d0], 'REDECODE': [0x100067c8], 'SWITCHES': {}},
    # Carried over from 2026-09-03 by `tools/version/newbuild.py carry`,
    # then re-checked by the discovery pass. No code references the modern
    # menus_conf1win, menus_display and menus_addons (recomp/meta/
    # builds.json). The menu table 0x10372000..0x10376400 is byte-identical
    # to 2026-09-03's, so they keep 0x10375064, 0x10375b0c and 0x103740ec.
    # The cexi_fx_spell_edi hook and cexi_region were read by hand the same
    # way.
    ('ffximain', '2026-10-05'): {
        'NOT_CODE': [0x1030df80, 0x1030ef80, 0x1030eff0, 0x10310f40, 0x1030fdd0, 0x1015bee0, 0x101aec08, 0x100657d0, 0x100f46b0, 0x1015d7e0],
        'REDECODE': [0x1015bedd, 0x101aec07, 0x10310f38, 0x100657ce],
        'SWITCHES': {0x10006412: 21, 0x10006ff7: 11, 0x1022221d: 9, 0x102a72f8: 4, 0x102bad19: 6},
    },
    ('ffxi', '2026-10-05'): {
        'NOT_CODE': [0x100067d0],
        'REDECODE': [0x100067c8],
        'SWITCHES': {},
    },
    # Carried over from 2026-10-05 by `tools/version/newbuild.py carry`,
    # then re-checked by the discovery pass. These were read by hand with
    # `newbuild.py dis` on both builds. All are in recomp/meta/builds.json,
    # none is a verdict.
    #   Same instructions at the neighbours' delta (+0x15b6, +0x15d0,
    #   +0x1610): patches ahcolors 0x101f6acd (mov ebp,0x80808080 imm),
    #   quicksets 0x101a9132 (jne after call), statustimers 0x10229a6a
    #   (test eax,eax / je), trimspells 0x101afff6 (push 1), cexi_slots
    #   0x101688b7, 0x1022c8c4 (cmp esi,<recast+0x802>) and 0x1022c688
    #   (mov ax,[eax*2+recast]).
    #   frame_net 0x100fa2d0 (+0x150, same body, stores cexi_player).
    #   page_ctor 0x10197f50 (+0x15d0).
    #   The menu table grew (menus_end +0x10cc). Each entry is unique:
    #   menus_conf1win is the second "menu    conf1win" entry at 0x10376130,
    #   menus_display "tkdebug dbdelsel" at 0x10376bd8, menus_addons
    #   "menu    oplev" at 0x10375134.
    #   cexi_fx_spell_edi 0x100a8e9c and cexi_region are unchanged.
    ('ffximain', '2026-11-02'): {
        'NOT_CODE': [0x1030f580, 0x10310580, 0x103105f0, 0x10312540, 0x103113d0, 0x1015d4b0, 0x101b01d8, 0x100657d0, 0x100f47f0, 0x1015edb0],
        'REDECODE': [0x1015d4ad, 0x101b01d7, 0x10312538, 0x100657ce],
        'SWITCHES': {0x10006412: 21, 0x10006ff7: 11, 0x1022382d: 9, 0x102a8908: 4, 0x102bc329: 6},
    },
    ('ffxi', '2026-11-02'): {
        'NOT_CODE': [0x100067d0],
        'REDECODE': [0x100067c8],
        'SWITCHES': {},
    },
    # 2010-03-16: a 2010 retail install (patch.ver 30100317_3), carried
    # from 2025-11-12 with each site checked by disassembly. Two 2025-11-12
    # sites have no match in this build: the 11-case switch
    # (cmp edx,-5 / jb ; cmp edx,5 / ja) and the `mov [edi+0xccc],esi`
    # false start.
    ('ffximain', '2010-03-16'): {
        'NOT_CODE': [0x10006610,                          # 21-case table of the switch at 0x10005c39, after a ret
                     0x100d7960,                          # 4-entry jump table after `ret; nop` (0x100d7887, ...)
                     0x10128aa0,                          # 4-entry jump table after a ret (0x10128a28, ...)
                     0x102a7ac0, 0x102a7b30,              # 16-byte records {ptr, int, flags, 0} in .text
                     0x102a9a70,                          # inside an 11-byte `mov eax,[0x103c780c]; jmp [eax+off]` stub
                     # New in this build (its own gate):
                     0x102a6ac0,                          # 256 16-byte records {0x102d48bc, i, 0x8000i0c, 0} up to 0x102a7ac0
                     0x1016cf4a,                          # inside `mov ecx,[eax+0x18]` at 0x1016cf48
                     0x10256de0,                          # inside `or ah,1` (80 cc 01) at 0x10256dde, its 0xcc read as padding
                     0x101cc483],                         # inside `mov al,[0x103f0477]` at 0x101cc480, a function start
        'REDECODE': [0x102a9a68, 0x1016cf48, 0x10256dde, 0x101cc480],
        'SWITCHES': {
            0x10005c39: 21,  # cmp ecx,-10 / jb ; cmp ecx,10 / ja ; add ecx,10; entries 21-22 are padding
            0x101c5c7d: 9,   # ecx = byte [ebx+0x101c5eb0]; 9 entries, then the index bytes
            0x1023fe58: 4,   # ecx = arg [esp+0x38]; entry 4 is 0x90909090 padding
        },
    },
    ('ffxi', '2010-03-16'): {'NOT_CODE': [0x10006680],  # inside the 11-byte stub at 0x10006678 (jmp [eax+0xe90])
                             'REDECODE': [0x10006678], 'SWITCHES': {}},
    # 2009-07-09: the July 2009 PC install (patch.ver 30090710_2), carried
    # from 2010-03-16. carry could not place one site: the first of two
    # functions starting `mov al,[g]; push esi; test al,al; mov esi,ecx;
    # jne +0x1f; mov eax,[g2]`. Both builds have them in the same order:
    # 0x101cc480 and 0x101cda90 in 2010-03-16, 0x101cb260 and 0x101cc9e0
    # here.
    ('ffximain', '2009-07-09'): {
        'NOT_CODE': [0x10006610,                          # 21-case table of the switch at 0x10005c39, after a ret
                     0x100d76e0,                          # 4-entry jump table after `ret; nop`
                     0x10127c50,                          # 4-entry jump table after a ret
                     0x102a6a40, 0x102a6ab0,              # 16-byte records {ptr, int, flags, 0} in .text
                     0x102a89f0,                          # inside the 11-byte `mov eax,[g]; jmp [eax+off]` stub
                     0x102a5a40,                          # 256 16-byte records up to 0x102a6a40
                     0x1016c02a,                          # inside `mov ecx,[eax+0x18]` at 0x1016c028
                     0x10255d30,                          # inside `or ah,1` (80 cc 01) at 0x10255d2e
                     0x101cb263,                          # inside `mov al,[0x103ec9f7]` at 0x101cb260, a function start
                     # New in this build (its own gate):
                     0x1004bd10, 0x1004c010,              # inside `je` (0f 84 90 ..) at 0x1004bd0d / 0x1004c00d, the 0x90 read as padding
                     0x1004e660,                          # jump table of the switch above it, after `ret 4; nop`
                     0x1008f2b0],                         # 2-entry jump table {0x1008f25b, 0x1008f25f} and its index bytes, after a ret
        'REDECODE': [0x102a89e8, 0x1016c028, 0x10255d2e, 0x101cb260, 0x1004bd0d, 0x1004c00d],
        'SWITCHES': {0x10005c39: 21, 0x101c4ced: 9, 0x1023eda8: 4},
    },
    ('ffxi', '2009-07-09'): {
        'NOT_CODE': [0x10006680],
        'REDECODE': [0x10006678],
        'SWITCHES': {},
    },
}


def build_of(prog):
    mem = prog.getMemory()
    base = prog.getImageBase()
    lfanew = mem.getInt(base.add(0x3c))
    ts = mem.getInt(base.add(lfanew + 8)) & 0xFFFFFFFF
    if ts not in BUILDS:
        raise Exception('unknown build: PE timestamp 0x%08x; add it to recomp/discovery/verdicts.py (tools/version/newbuild.py carry)' % ts)
    return BUILDS[ts]


def verdicts(prog):
    module = prog.getName().split('.')[0].lower()
    key = (module, build_of(prog))
    if key not in VERDICTS:
        raise Exception('no manual verdicts for %s %s; add them to recomp/discovery/verdicts.py' % key)
    return VERDICTS[key]
