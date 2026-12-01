/*
 * The addon host's internals, shared by its C files. The rest of host64
 * uses addons.h.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "xi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct lua_State lua_State;

/* Which API an addon is written for. */
enum {
	XI_KIND_XI, /* ours: xi.* */
	XI_KIND_ASHITA, /* Ashita v4 */
	XI_KIND_WINDOWER, /* Windower 4 */
	XI_KINDS,
};
/* "xi", "ashita", "windower" */
extern const char *const xi_kind_name[XI_KINDS];

/*
 * An addon's time in one kind of call (prof.c). Self time only, without
 * the addons it called into.
 */
typedef struct XiProfSlot {
	uint64_t calls, wall_ns, cpu_ns, max_ns;
} XiProfSlot;
/*
 * frame, present, postrender, packet_in, packet_out, text_in, text_out,
 * command, key, mouse, load, other (prof.c's names).
 */
#define XI_PROF_SLOTS 12

typedef struct Addon {
	char name[64];
	int kind;
	char dir[1024]; /* its folder, host path, trailing '/' */
	char file[1024]; /* its main .lua */
	lua_State *L;
	int hooks; /* registry ref to the table xi.lua returns */
	/* Faulted in native code. Its state is abandoned and never entered. */
	int dead;
	int unloading; /* asked to unload while an addon was running */
	/* An addon that keeps failing for 5 s is unloaded. */
	uint64_t err_since, err_last;
	char err_text[256];
	unsigned err_repeats;
	/*
	 * The events it has handlers for, set by xi.lua's events.on and off
	 * through native.listen. Other events are not raised to it.
	 * listen_all is set when there are more names than fit.
	 */
	char listen[24][24];
	unsigned nlisten, listen_all;
	/* Time in Lua per kind of call, since the last /addon prof reset. */
	XiProfSlot prof[XI_PROF_SLOTS];
	uint64_t prof_frame_ns; /* in the current frame */
	int heap_kb; /* its Lua heap after its last call */
} Addon;

/*
 * --addon-harness: no game is running. Chat lines go to stdout, commands
 * are routed directly, and there is no GPU.
 */
extern int xi_headless;
/* Opens a web page in the player's browser. Never from the harness. */
int xi_open_url(const char *url);

/* --- registry (core.c) ---------------------------------------------------- */

unsigned xi_addon_count(void);
Addon *xi_addon_at(unsigned i);
Addon *xi_addon_find(const char *name);
/*
 * kind -1 loads from the first folder (xi, ashita, windower) that has it.
 * Returns 1 on success. Errors go to chat.
 */
int xi_addon_load(const char *name, int kind);
/* Unload now, or as soon as no Lua is running. */
void xi_addon_unload(Addon *a);
void xi_addon_reload(Addon *a);
/*
 * Loads a built-in xi addon whose source is embedded from
 * host/addons/lua/<name>.lua.
 */
int xi_addon_load_builtin(const char *name);
/* The addon whose Lua is running on this thread (NULL outside Lua). */
Addon *xi_current(void);
/*
 * Records an addon's first handler for an event (on) or its last one
 * gone (off). xi_raise skips addons with no handler.
 */
void xi_listen(Addon *a, const char *name, int on);
/*
 * Reports an addon's Lua error. The first line goes to chat once, all of
 * it to the log.
 */
void xi_addon_error(Addon *a, const char *where, const char *msg);

/*
 * <data dir>/<kind>/ (ashita/, windower/, xi/), with a trailing '/'. Each
 * follows that ecosystem's install layout.
 */
const char *xi_kind_root(int kind);

/* --- events (core.c) ------------------------------------------------------ */

/*
 * One event raised to every addon, in load order. The C side fills what
 * the event has. Each addon's Lua sees it as a table (xi.lua) and may set
 * blocked, a modified buffer or mode. The compat layers (ashita.lua,
 * windower.lua) turn it into their own events.
 */
typedef struct XiEvent {
	const char *
		name; /* command, text_in, text_out, packet_in, packet_out, key, mouse, frame, ... */
	int mode, injected, blocked;
	uint32_t id;
	const uint8_t *data;
	size_t size; /* the original: command line, chat text, packet */
	uint8_t *mod;
	size_t mod_size,
		mod_cap; /* the modified copy, updated from Lua (mod_cap 0: none) */
	int mode_mod;
	const uint8_t *chunk;
	size_t chunk_size; /* packets: the whole buffer's packets */
	uint32_t sequence;
	int x, y, delta, msg; /* mouse: window message, game pixels, wheel */
	uint32_t key, flags, vk;
	int down; /* keys: DIK code, flags, virtual key */
	int handled; /* any addon returned true */
} XiEvent;

void xi_raise(XiEvent *e);
/* Raises a drawing event with no data (present, postrender). */
void xi_frame_draw(const char *name);
/*
 * xi_ui_scale is the size of the addons' pixel in back buffer pixels
 * (Config > Interface > Addons, modern_addon_scale). xi_ui_size is the
 * screen in addon pixels: the back buffer's size over the scale. Addons
 * draw, place and get the mouse in these units. The overlay scales them
 * up as it draws (gui.cpp).
 */
float xi_ui_scale(void);
void xi_ui_size(uint32_t *w, uint32_t *h);
/* Raises to addons of one kind only (-1: all). */
void xi_raise_kind(XiEvent *e, int kind);

/* --- hooks and chat (hooks.c) --------------------------------------------- */

/*
 * Queues a line for the game alone, next frame. It has already been
 * through the host's commands and the addons: a line text_out changed,
 * or an alias nobody handled.
 */
void xi_chat_queue_game(int mode, const char *line);
/* How much of a line the game's command parser gets (hooks.c has why). */
size_t xi_game_line_len(const char *line);
/*
 * Whether text_in sees the game's own lines (chat, battle and system
 * messages), not only the host's.
 */
int xi_chat_game_lines(void);

void xi_hooks_init(void);
void xi_hooks_frame(void); /* chat lines and commands queued for the game */
/* The chat input line's text and whether it is open. */
int xi_chat_input(char *out, size_t n);
int xi_chat_input_open(void);
/*
 * Whether the player is typing in the chat line (state 4 or 5; 3 is
 * idle). iOS shows its keyboard then.
 */
int xi_chat_typing(void);
void xi_chat_set_input(const char *text);
/*
 * Queues a whole packet, header included, for the next buffer. The addons
 * handle it there.
 */
void xi_packet_inject(int outgoing, const uint8_t *p, size_t n);
/*
 * An addon's packet (Ashita's AddOutgoingPacket and AddIncomingPacket,
 * Windower's packets.inject). It goes through the addons' handlers now,
 * with injected set, then is queued as they left it. Ashita does the same,
 * and LuAshitacast relies on it: it re-injects under a flag it clears
 * straight after.
 *
 * Injected from a handler of an injected or queued packet, it is still
 * handled at once, one level deep (hooks.c, INJECT_DEPTH). Deeper than
 * that, it waits for the next buffer and is handled there.
 */
void xi_packet_inject_handled(int outgoing, const uint8_t *p, size_t n);
/*
 * The last packet of an id seen in a direction, up to 0x200 bytes.
 * Returns its size, or 0.
 */
size_t xi_packet_last(int outgoing, uint16_t id, uint8_t *out, size_t cap,
		      uint64_t *when_ms);
/*
 * Runs a plain buffer (0x1C header, then packets) through the pipeline as
 * the packet hooks do. For the harness.
 */
size_t xi_packets_process(int outgoing, const uint8_t *buf, size_t size,
			  uint8_t *out, size_t cap);

/* --- profile (prof.c) ----------------------------------------------------- */

/*
 * Times one call into an addon's Lua: begin before it, end after. where
 * is the event's name, "frame", "load" and so on. Calls nest, as with a
 * command from an addon. Each addon is charged its own time only.
 */
typedef struct XiProfMark {
	uint64_t wall, cpu;
	int heap_kb;
} XiProfMark;
void xi_prof_begin(XiProfMark *m, Addon *a);
void xi_prof_end(const XiProfMark *m, Addon *a, const char *where);
/*
 * Sets the event being raised, for the slow-call log. Returns the one
 * before, for a raise inside a raise.
 */
const XiEvent *xi_prof_event(const XiEvent *e);
/*
 * Call at the start of every frame. Logs a frame that came late and the
 * addons' share of the wait.
 */
void xi_prof_frame(void);
/* Call at the end of the addon host's frame (addons_frame). */
void xi_prof_frame_end(void);
/* /addon prof [reset | slow <ms> | <name>] */
void xi_prof_command(char w[][256], int n);

/* --- code patches (patch.c) ----------------------------------------------- */

/*
 * An addon is about to write n bytes at addr through xi.memory. Reported
 * if it is in the game's code.
 */
void xi_code_patch(Addon *a, uint32_t addr, const uint8_t *bytes, uint32_t n);
/* Call every frame. Finds code changed by other means (ffi stores). */
void xi_patch_watch(void);
/*
 * How many code changes were seen so far: writes through xi.memory and
 * the watcher's finds. Cached pattern scans depend on it.
 */
uint32_t xi_code_changes(void);
/*
 * Whether code changes are seen at all, that is, the watcher has its
 * snapshot of the code.
 */
int xi_code_watched(void);
/*
 * An addon is about to write n bytes at addr through xi.memory. If they
 * cover the game's frame-rate divisor, host64 takes the new value as the
 * addon's frame rate (AddonsSetup.fps_request). Otherwise host64 would put
 * its own back the next frame.
 */
void xi_fps_write(uint32_t addr, const uint8_t *bytes, uint32_t n);
/*
 * Windower's "//config" FrameRateDivisor: the divisor asked for, or -1 for
 * the player's own.
 */
void xi_fps_request(int divisor);

/* --- commands (cmd.c) ----------------------------------------------------- */

/*
 * Routes a line from the command line, or an injected one. Returns 1 if
 * the host or an addon handled it, so the game doesn't see it.
 */
int xi_command(const char *line, int mode, int injected);
/*
 * Runs a script file (a kind's scripts/<name>.txt, or a path). Each line
 * runs as if typed.
 */
int xi_exec_script(const char *name, int kind);
/* Scripts' waits, and the boot script on the first frame. */
void xi_cmd_frame(void);
/*
 * Config > Addons' list (manage.c). Loads the switched-on addons on the
 * first frame, then follows the page's switches.
 */
void xi_manage_frame(void);
/* Aliases: /alias add /foo /bar. */
void xi_alias_set(const char *name, const char *expansion);

/* --- input (input.c) ------------------------------------------------------ */

void xi_input_init(void);
/*
 * Binds in Ashita's /bind or Windower's bind syntax, with key text like
 * "^!f1". Returns 1 if parsed.
 */
int xi_bind(const char *key, const char *command, int down_too);
int xi_unbind(const char *key);
void xi_bind_list(void);
/* DIK key state as the game last read it. */
int xi_key_down(uint32_t dik);
/*
 * The DIK code of a key name as binds take it ("enter", "numpad5", "f1",
 * or "0x1C" for a DIK code). -1 if unknown.
 */
int xi_key_code(const char *name);
/*
 * Presses (down 1) or releases a key for the game, as the keyboard would,
 * whether or not the window has focus.
 */
void xi_key_inject(uint32_t dik, int down);
/*
 * Presses or releases a test gamepad button: a b x y lb rb lt rt back
 * start guide ls rs up down left right. The pad is an SDL virtual Xbox
 * pad, attached on first use, or at start with FFXI_TEST_PAD set. Returns
 * 0 for no such button.
 */
int xi_pad_inject(const char *name, int down);

/* --- the overlay (gui.cpp) ------------------------------------------------ */

void xi_gui_init(void);
/* Call between the addons' frame events and the frame going out. */
void xi_gui_begin(uint32_t w, uint32_t h);
void xi_gui_end(void);
/* The Gamepad window (F12, host/modern.c), inside the overlay's frame. */
void xi_gui_gamepad(void);
int xi_gui_in_frame(void);
/*
 * Call around one addon's drawing event. Whatever it leaves open in ImGui
 * is closed and logged.
 */
void xi_gui_addon_begin(void);
void xi_gui_addon_end(Addon *a);
/* Input. Returns 1 when the overlay takes it, so the game must not see it. */
int xi_gui_mouse(int msg, int x, int y, int delta);
int xi_gui_key(uint32_t vk, int down, uint32_t scancode);
int xi_gui_text(const char *utf8);
/* The game's window gaining (1) or losing (0) focus, or the mouse leaving. */
void xi_gui_focus(int on);
void xi_gui_mouse_leave(void);
int xi_gui_wants_keyboard(void);
int xi_gui_wants_mouse(void);
/*
 * Frees the objects an addon owns (text objects, primitives, textures)
 * when it unloads.
 */
void xi_gui_free_owned(Addon *a);
/*
 * The addons are gone (addons_shutdown), so the overlay draws nothing
 * more. What it drew last frame (text objects, Direct3D draws, ImGui)
 * points at freed textures, which would draw white.
 */
void xi_gui_stop(void);

/* --- Lua (lua_xi.c) ------------------------------------------------------- */

/* Pushes the native xi table for an addon's state. */
void xi_lua_open(lua_State *L, Addon *a);
/*
 * An embedded Lua source, from generated/addons_lua.c (built from
 * host/addons/lua/).
 */
const char *xi_embedded(const char *name, size_t *size);

#ifdef __cplusplus
}
#endif
