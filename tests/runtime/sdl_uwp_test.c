/*
 * Checks Xbox SDL focus, ticks and event delivery without the UWP app.
 * tools/build.py sdltest builds and runs it on Windows.
 */
#include <assert.h>
#include <stdio.h>

#include <SDL3/SDL.h>

#include "../../runtime/portable/uwp_bridge.h"

int main(void)
{
	SDL_Window *window;
	SDL_Event event = { 0 }, got;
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
	while (SDL_PollEvent(&got))
		;
	assert(!SDL_PushEvent(NULL));
	event.type = SDL_EVENT_MOUSE_WHEEL;
	event.wheel.y = 1.0f;
	assert(SDL_PushEvent(&event));
	event.wheel.y = 2.0f;
	assert(SDL_PollEvent(&got));
	assert(got.type == SDL_EVENT_MOUSE_WHEEL);
	assert(got.wheel.y == 1.0f);
	assert(got.common.timestamp > 0);
	assert(got.common.timestamp == event.common.timestamp);
	assert(!SDL_PollEvent(&got));
	SDL_DestroyWindow(window);
	assert(SDL_GetKeyboardFocus() == NULL);
	puts("sdl_uwp_test: ok");
	return 0;
}
