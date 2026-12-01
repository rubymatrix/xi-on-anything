/*
 * SPDX-License-Identifier: MIT
 * The resident loader's reload stub (return_area.h). Copied to 0x80001800
 * with go.S's code right behind it, where libogc's exit, __reload and the
 * watchdog jump. To libogc it looks like the Homebrew Channel's stub
 * ("STUBHAXX" after its first word), and the area's magic follows.
 *
 * An exit has shut the system down, but a crash's __reload or the
 * watchdog's jump may not have. So it first quiets what could still write
 * memory: the GPU's FIFO reads stop and its command processor resets, the
 * audio DMA stops and the DSP halts. Then it falls into go.S with the
 * loader's DOL in MEM2 as both header and copy.
 * Only relative branches: it runs at another address than it was linked at.
 */
    .section .rodata.xi_ret, "a"
    .align 5
    .globl xi_ret
    .globl xi_ret_end
xi_ret:
    b       1f
    .ascii  "STUBHAXX"
    .long   0x58495254            /* XI_RETURN_MAGIC: our loader's stub */
1:  mfmsr   3
    rlwinm  3, 3, 0, 17, 15       /* external interrupts off */
    mtmsr   3
    isync
    lis     4, 0xCC00
    lhz     5, 2(4)               /* CP control: GPU FIFO reads off */
    rlwinm  5, 5, 0, 16, 30
    sth     5, 2(4)
    /* Reset the command processor (PI 0x3018), as libogc's GX_AbortFrame
       does. A crash leaves the GPU in the middle of a command, and the
       next program's GX would wait for a token that never comes. */
    li      5, 1
    stw     5, 0x3018(4)
    mftb    6
2:  mftb    7
    subf    7, 6, 7
    cmplwi  7, 200
    blt     2b
    li      5, 0
    stw     5, 0x3018(4)
    mftb    6
3:  mftb    7
    subf    7, 6, 7
    cmplwi  7, 50
    blt     3b
    lhz     5, 0x5036(4)          /* audio DMA off */
    rlwinm  5, 5, 0, 17, 31
    sth     5, 0x5036(4)
    lhz     5, 0x500A(4)          /* DSP halted, interrupt bits kept */
    andi.   5, 5, 0xFF57
    ori     5, 5, 4
    sth     5, 0x500A(4)
    sync
    lis     3, 0x9337             /* XI_RETURN_DOL_AT = 0x93372000 */
    ori     3, 3, 0x2000
    mr      4, 3
xi_ret_end:
