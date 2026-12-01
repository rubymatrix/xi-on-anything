/* The launcher's font (font.bin, launcher_font.h) in its program's data.
   The build passes the file's path as XI_LFONT_BIN. */
    .section .rodata.xi_lfont_bin, "a"
    .balign 4
    .globl xi_lfont_bin
    .globl xi_lfont_bin_end
xi_lfont_bin:
    .incbin XI_LFONT_BIN
xi_lfont_bin_end:
