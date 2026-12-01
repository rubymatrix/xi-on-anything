/*
 * What wii_audio_test.c calls in platforms/wii/sdl_wii.c, which has no
 * header of its own for them.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

struct SDL_Mutex;

void xi_audio_render(int16_t *out, uint32_t frames);
uint32_t xi_audio_direct_open(void (*mix)(int32_t *acc, uint32_t frames));
int xi_audio_output_dropped(void);
int xi_wii_audio_on(void);
void xi_audio_tick(void);
void xi_audio_mix_step(void);
void xi_audio_counters(uint32_t *ticks, uint32_t *mutes, uint32_t *mixed,
		       uint32_t *walked, uint32_t *late);

/* The real functions behind the test's --wrap wrappers. */
int __real_xi_audio_pin(uint32_t ea, uint32_t size);
int __wrap_xi_audio_pin(uint32_t ea, uint32_t size);
void __real_xi_audio_unpin(uint32_t ea, uint32_t size);
void __wrap_xi_audio_unpin(uint32_t ea, uint32_t size);
bool __real_SDL_TryLockMutex(struct SDL_Mutex *m);
bool __wrap_SDL_TryLockMutex(struct SDL_Mutex *m);
int __real_k_event_try_set(uint32_t h);
int __wrap_k_event_try_set(uint32_t h);
