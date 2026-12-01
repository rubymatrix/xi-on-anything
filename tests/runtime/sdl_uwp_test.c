#include <assert.h>
#include <stdio.h>

#include <SDL3/SDL.h>

#include "../../runtime/portable/uwp_bridge.h"

int main(void)
{
	SDL_Window *window;
	Uint64 ns = SDL_GetTicksNS();

	assert(ns > 0);
	assert(SDL_GetTicksNS() >= ns);

	uwp_focus(1);
	assert(SDL_GetKeyboardFocus() == NULL);
	window = SDL_CreateWindow("focus test", 640, 360, 0);
	assert(window);
	assert(SDL_GetKeyboardFocus() == window);
	uwp_focus(0);
	assert(SDL_GetKeyboardFocus() == NULL);
	uwp_focus(1);
	assert(SDL_GetKeyboardFocus() == window);
	SDL_DestroyWindow(window);
	assert(SDL_GetKeyboardFocus() == NULL);
	puts("sdl_uwp_test: ok");
	return 0;
}
