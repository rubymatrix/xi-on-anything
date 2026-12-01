#include <assert.h>
#include <stdio.h>

#include <SDL3/SDL.h>

#include "../../platforms/web/web_bridge.h"

int main(void)
{
	SDL_Window *window;
	Uint64 ms = SDL_GetTicks(), ns = SDL_GetTicksNS();

	assert(ns / 1000000 >= ms);
	assert(ns / 1000000 <= SDL_GetTicks());

	web_focus(1);
	assert(SDL_GetKeyboardFocus() == NULL);
	window = SDL_CreateWindow("focus test", 640, 360, 0);
	assert(window);
	assert(SDL_GetKeyboardFocus() == window);
	web_focus(0);
	assert(SDL_GetKeyboardFocus() == NULL);
	web_focus(1);
	assert(SDL_GetKeyboardFocus() == window);
	SDL_DestroyWindow(window);
	assert(SDL_GetKeyboardFocus() == NULL);
	puts("sdl_web_test: ok");
	return 0;
}
