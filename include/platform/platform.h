/**
 * Platform Abstraction
 *
 * Provides a common interface for windowing, input, and timing
 * across different backends (SDL2, Win32, etc.)
 */

#ifndef PLATFORM_H
#define PLATFORM_H

#include <stdint.h>
#include <stdbool.h>
#include "hal/dc_hardware.h"

/* Initialize the platform (create window, init audio, etc.) */
int platform_init(int width, int height, const char *title);

/* Shutdown and cleanup */
void platform_shutdown(void);

/* Poll input events, returns false if quit requested */
bool platform_poll_events(DCHardware *hw);

/* Swap framebuffer (present frame) */
void platform_swap_buffers(void);

/* Set window title */
void platform_set_title(const char *title);

/* Get current time in milliseconds */
uint64_t platform_get_ticks_ms(void);

/* Microseconds since start. The millisecond clock above is GetTickCount64 on
 * Windows, which moves in 15.6ms steps - too coarse for anything that has to
 * happen more than sixty times a second, such as the AICA's sample-rate
 * timers. Monotonic, but not related to the millisecond clock's origin. */
uint64_t platform_get_ticks_us(void);

/* Audio out: 44.1 kHz, stereo, signed 16-bit. push queues `frames` stereo
 * frames; queued_frames says how many are still waiting to be played. Both
 * are no-ops without SDL2 (or with DCRECOMP_NO_AUDIO set). */
void platform_audio_push(const int16_t *lr, int frames);
int  platform_audio_queued_frames(void);

/* Close the window and audio, flush the log and exit the process. */
void platform_quit(void);

/* Sleep for specified milliseconds */
void platform_sleep_ms(uint32_t ms);

#endif /* PLATFORM_H */
