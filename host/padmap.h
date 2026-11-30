/*
 * Config > Controller: builds an SDL gamepad mapping (SDL_AddGamepadMapping)
 * for a controller SDL maps wrong or not at all, such as a handheld's
 * built-in one. Each control is recorded by pressing it (padmap_listen)
 * or picked from a list. Mappings are saved in <data dir>/gamepads.txt in
 * SDL's gamecontrollerdb format, one line per controller GUID, and loaded
 * again at the next start (padmap_init).
 *
 * The controller is the first connected one that is not the touch
 * controls' pad (host/touch.c). Call from the game thread, which pumps
 * SDL's events.
 */
#pragma once

enum {
	PADMAP_NCTL =
		20, /* A B X Y LB RB LT RT L3 R3 Start Back, D-pad, sticks */
	PADMAP_NBUTTON_CHOICES = 61,
	PADMAP_NAXIS_CHOICES = 17,
	PADMAP_BUTTONS =
		100, /* padmap_listen: a gamepad button */
};

/* The saved mappings, added to SDL's. */
void padmap_init(const char *data_dir);

/*
 * Control c's name, whether it is a stick axis (axis choices) or a
 * button (button choices), and the label for choice i of its kind
 * ("Button 3", "Axis 2 +", "Hat Up").
 */
const char *padmap_label(int c);
int padmap_is_axis(int c);
const char *padmap_choice(int axis, int i);

/*
 * Opens the controller for the page (0 if there is none) and gives its
 * name. It is closed when the page closes.
 */
int padmap_open(void);
const char *padmap_device(void);
void padmap_close(void);

/*
 * Control c's current choice, 0 for None or for a value with no label.
 * Setting a choice applies and saves the mapping at once.
 */
int padmap_get(int c);
void padmap_set(int c, int choice);

/*
 * Records control c from the next button pressed, hat moved or axis
 * pushed past half way. For a stick it takes the axis pushed furthest,
 * with right or down as positive. It waits as long as needed.
 * padmap_listen(-1) stops.
 *
 * Call padmap_poll each frame. It returns 1 when a control was recorded,
 * applied and saved. padmap_listening gives the control being recorded,
 * or -1. padmap_settling is true after a recording until the controller
 * is released. Until then the game sees its pads at rest
 * (input_hold_pads), so the press does nothing in the game.
 */
void padmap_listen(int c); /* -1: stop recording (cancelled: nothing changes) */
int padmap_poll(void);
int padmap_listening(void);
int padmap_settling(void);
/*
 * After padmap_listen(PADMAP_BUTTONS) records: the SDL_GamepadButton
 * pressed, SDL_GAMEPAD_BUTTON_COUNT for the left trigger, + 1 for the
 * right, or -1 for none. Nothing is applied. The caller sets it in the
 * game's own map (Config > Gamepad).
 */
int padmap_button(void);
/*
 * Control c's current value through the mapping: a button 0 or 1, a
 * trigger 0 to 1, a stick axis -1 to 1 (right and down positive).
 */
float padmap_live(int c);
/* Control c's value in a few letters ("B5", "A2 rev", "A4+", "Hat Up", "-" none). */
const char *padmap_short(int c);
/* What to ask for while control c is recorded ("Press the button for A.") */
const char *padmap_prompt(int c);

/*
 * For tests/host/padmap_test.c: control c's mapping value ("b3", "a1~"),
 * and the full mapping string as given to SDL.
 */
const char *padmap_value(int c);
int padmap_mapping(char *out, int n);
