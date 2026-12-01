/*
 * SPDX-License-Identifier: MIT
 * The resident loader's last step. Copied to the top of MEM1 and run there
 * with interrupts off, or behind the reload stub at 0x80001800
 * (return_stub.S). It copies the DOL's sections from the copy in MEM2 to
 * their places, writes them back from the data cache, empties the
 * instruction cache over them, clears the bss and jumps to the entry.
 * r3 is the header (the copy's first 256 bytes), r4 the copy.
 * Only relative branches and registers: no stack and no calls, because the
 * loader's own memory is written over.
 */
    .section .rodata.xi_go, "a"
    .align 5
    .globl xi_go
    .globl xi_go_end
xi_go:
    mr      31, 3                 /* the header */
    mr      30, 4                 /* the copy */
    li      29, 0                 /* the section */
1:  slwi    9, 29, 2
    add     10, 31, 9
    lwz     5, 0(10)              /* its offset in the file */
    lwz     6, 72(10)             /* its address */
    lwz     7, 144(10)            /* its size */
    cmpwi   7, 0
    beq     4f
    add     5, 5, 30
    mr      8, 6
    addi    9, 7, 3
    srwi    9, 9, 2
    mtctr   9
2:  lwz     0, 0(5)
    stw     0, 0(8)
    addi    5, 5, 4
    addi    8, 8, 4
    bdnz    2b
    mr      8, 6
    addi    9, 7, 31
    srwi    9, 9, 5
    addi    9, 9, 1
    mtctr   9
3:  dcbst   0, 8
    sync
    icbi    0, 8
    addi    8, 8, 32
    bdnz    3b
4:  addi    29, 29, 1
    cmpwi   29, 18
    blt     1b
    lwz     6, 216(31)            /* the bss */
    lwz     7, 220(31)
    cmpwi   7, 0
    beq     7f
    li      0, 0
    mr      8, 6
    addi    9, 7, 3
    srwi    9, 9, 2
    mtctr   9
5:  stw     0, 0(8)
    addi    8, 8, 4
    bdnz    5b
    mr      8, 6
    addi    9, 7, 31
    srwi    9, 9, 5
    addi    9, 9, 1
    mtctr   9
6:  dcbst   0, 8
    addi    8, 8, 32
    bdnz    6b
7:  sync
    isync
    lwz     0, 224(31)            /* the entry */
    mtctr   0
    bctr
xi_go_end:
