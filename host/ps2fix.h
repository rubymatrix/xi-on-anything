/* The PS2 fixes that work in the game's code (ps2fix.c); d3d8.c draws more */
#ifndef XI_PS2FIX_H
#define XI_PS2FIX_H

/*
 * Checks this build's sites against the game's bytes and sets the hooks.
 * Logs why when it cannot.
 */
void ps2fix_setup(void);

#endif
