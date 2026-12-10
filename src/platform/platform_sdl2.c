#include <stdlib.h>
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#include <time.h>
#include <unistd.h>
#endif
/**
 * SDL2 Platform Layer
 *
 * Provides window creation, input handling, and audio output using SDL2.
 * This is the bridge between the Dreamcast HAL and the host PC.
 */

#include "recompiler/sh4_cpu.h"
#include "hal/dc_hardware.h"
#include <stdio.h>
#include <stdbool.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

/* Forward declarations - will use SDL2 when available */
/* For initial build, we use stub implementations */

#ifndef HAS_SDL2

/* Stub platform layer for initial build without SDL2 */

typedef struct {
    int width;
    int height;
    bool fullscreen;
    bool running;
    uint64_t frame_count;
} PlatformState;

static PlatformState g_platform = {0};

int platform_init(int width, int height, const char *title) {
    g_platform.width = width;
    g_platform.height = height;
    g_platform.fullscreen = false;
    g_platform.running = true;
    g_platform.frame_count = 0;

    printf("[PLATFORM] Initialized %dx%d window: %s\n", width, height, title);
    printf("[PLATFORM] (SDL2 not linked - running in headless mode)\n");
    return 0;
}

void platform_shutdown(void) {
    printf("[PLATFORM] Shutdown after %llu frames\n",
           (unsigned long long)g_platform.frame_count);
}

bool platform_poll_events(DCHardware *hw) {
    (void)hw;
    g_platform.frame_count++;

    /* In headless mode, run for a limited number of frames for testing */
    if (g_platform.frame_count >= 300) {
        printf("[PLATFORM] Headless frame limit reached\n");
        g_platform.running = false;
    }

    return g_platform.running;
}

void platform_swap_buffers(void) {
    /* No-op in headless mode */
}

void platform_set_title(const char *title) {
    printf("[PLATFORM] Title: %s\n", title);
}

uint64_t platform_get_ticks_us(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq;
    LARGE_INTEGER now;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return (uint64_t)((now.QuadPart * 1000000) / freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
#endif
}

uint64_t platform_get_ticks_ms(void) {
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

void platform_sleep_ms(uint32_t ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
    nanosleep(&ts, NULL);
#endif
}

void platform_audio_push(const int16_t *lr, int frames) { (void)lr; (void)frames; }
void platform_quit(void) { fflush(stdout); exit(0); }
int  platform_audio_queued_frames(void) { return 0; }

#else /* HAS_SDL2 */

#include <SDL.h>
#include <SDL_opengl.h>

static SDL_Window *g_window = NULL;
static SDL_GLContext g_gl_context = NULL;
static bool g_running = true;
static SDL_AudioDeviceID g_audio_dev;
static uint64_t g_title_reset;
static char g_title[128] = "Border Down";

int platform_init(int width, int height, const char *title) {
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER) < 0) {
        fprintf(stderr, "[PLATFORM] SDL2 init failed: %s\n", SDL_GetError());
        return -1;
    }

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);

    snprintf(g_title, sizeof g_title, "%s", title);
    g_window = SDL_CreateWindow(title,
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        width, height,
        SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE);

    if (!g_window) {
        fprintf(stderr, "[PLATFORM] Window creation failed: %s\n", SDL_GetError());
        return -1;
    }

    g_gl_context = SDL_GL_CreateContext(g_window);
    if (!g_gl_context) {
        fprintf(stderr, "[PLATFORM] GL context failed: %s\n", SDL_GetError());
        return -1;
    }

    /* No VSync. The emulated machine paces itself: VBlank comes from the
     * wall clock, and the game waits for it. Waiting for the display's own
     * vblank on top of that means two clocks, and a frame that runs a little
     * past 16.7 ms then waits for the next display refresh - 60 fps halves to
     * 30. DCRECOMP_VSYNC=1 turns it back on. */
    SDL_GL_SetSwapInterval(getenv("DCRECOMP_VSYNC") ? 1 : 0);

    printf("[PLATFORM] SDL2 initialized: %dx%d\n", width, height);
    return 0;
}

void platform_shutdown(void) {
    if (g_gl_context) SDL_GL_DeleteContext(g_gl_context);
    if (g_window) SDL_DestroyWindow(g_window);
    SDL_Quit();
    printf("[PLATFORM] SDL2 shutdown\n");
}

/* Leave cleanly: stop the sound, close the window, flush the log. The game
 * itself has nothing to save; nothing it runs needs unwinding. */
void platform_quit(void) {
    printf("[PLATFORM] quit requested\n");
    fflush(stdout); fflush(stderr);
    if (g_audio_dev) { SDL_PauseAudioDevice(g_audio_dev, 1); SDL_CloseAudioDevice(g_audio_dev); }
    if (g_gl_context) SDL_GL_DeleteContext(g_gl_context);
    if (g_window) SDL_DestroyWindow(g_window);
    SDL_Quit();
    exit(0);
}

bool platform_poll_events(DCHardware *hw) {
    SDL_Event event;
    if (g_title_reset && SDL_GetTicks64() > g_title_reset) {
        g_title_reset = 0;
        if (g_window) SDL_SetWindowTitle(g_window, g_title);
    }
    while (SDL_PollEvent(&event)) {
        switch (event.type) {
        case SDL_QUIT:
            platform_quit();
            break;

        case SDL_KEYDOWN:
        case SDL_KEYUP: {
            MapleController *ctrl = dc_maple_get_controller(hw, 0);
            if (!ctrl) break;
            bool pressed = (event.type == SDL_KEYDOWN);
            uint32_t bit = 0;

            /* Emulator keys, on press only: Esc quits, F11 / Alt+Enter toggle
             * fullscreen, F12 logs the sound channels. */
            if (pressed && !event.key.repeat) {
                SDL_Keycode k = event.key.keysym.sym;
                if (k == SDLK_ESCAPE) platform_quit();
                if (k == SDLK_F11 || (k == SDLK_RETURN && (event.key.keysym.mod & KMOD_ALT))) {
                    Uint32 fs = SDL_GetWindowFlags(g_window) & SDL_WINDOW_FULLSCREEN_DESKTOP;
                    SDL_SetWindowFullscreen(g_window, fs ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
                    break;
                }
                if (k == SDLK_F12) {
                    dc_aica_dump_channels();
                    SDL_SetWindowTitle(g_window, "Border Down  -  canales de audio anotados en el log");
                    g_title_reset = SDL_GetTicks64() + 2000;
                    break;
                }
            }

            switch (event.key.keysym.sym) {
            case SDLK_UP:     bit = CONT_DPAD_UP; break;
            case SDLK_DOWN:   bit = CONT_DPAD_DOWN; break;
            case SDLK_LEFT:   bit = CONT_DPAD_LEFT; break;
            case SDLK_RIGHT:  bit = CONT_DPAD_RIGHT; break;
            case SDLK_z:      bit = CONT_A; break;
            case SDLK_x:      bit = CONT_B; break;
            case SDLK_a:      bit = CONT_X; break;
            case SDLK_s:      bit = CONT_Y; break;
            case SDLK_RETURN: bit = CONT_START; break;
            case SDLK_q:      /* L trigger */
                ctrl->ltrig = pressed ? 255 : 0;
                break;
            case SDLK_w:      /* R trigger */
                ctrl->rtrig = pressed ? 255 : 0;
                break;
            default: break;
            }

            if (bit) {
                /* Buttons are active LOW on Dreamcast */
                if (pressed) ctrl->buttons &= ~bit;
                else ctrl->buttons |= bit;
            }
            break;
        }
        }
    }
    return g_running;
}

void platform_swap_buffers(void) {
    SDL_GL_SwapWindow(g_window);
}

void platform_set_title(const char *title) {
    if (g_window) SDL_SetWindowTitle(g_window, title);
}

uint64_t platform_get_ticks_ms(void) {
    return SDL_GetTicks64();
}

uint64_t platform_get_ticks_us(void) {
    static Uint64 freq;
    if (!freq) freq = SDL_GetPerformanceFrequency();
    return (uint64_t)((SDL_GetPerformanceCounter() * 1000000) / freq);
}

void platform_sleep_ms(uint32_t ms) {
    SDL_Delay(ms);
}

/* Audio: a ring buffer between the emulated sample clock (producer) and the
 * sound card (SDL callback, consumer). The two clocks run at the same nominal
 * rate, but the producer comes in bursts - a stall in the game, a long frame -
 * so the ring is kept near a small target: anything beyond the ceiling is
 * dropped as it arrives (that is latency nobody wants), and an underrun
 * repeats the last frame instead of dropping to zero, which would click.
 * SDL_QueueAudio had neither: a burst parked a fifth of a second of sound in
 * the queue for good, and its overflow guard threw whole chunks away. */
#define AUD_RING   16384                 /* frames, power of two */
/* Defaults; DCRECOMP_AUDIO_LATENCY (ms) moves the target, the ceiling is
 * twice it. */
static int AUD_TARGET = 1536;            /* ~35 ms */
static int AUD_CEIL   = 3072;            /* ~70 ms */
static int16_t g_ring[AUD_RING * 2];
static SDL_atomic_t g_wr, g_rd;          /* frame counters, wrap freely */
static int16_t g_last[2];
static int g_audio_state;   /* 0 = not tried, 1 = open, -1 = unavailable */
static unsigned g_underruns, g_dropped, g_pushed, g_consumed;

/* The consumer reads with a fractional step that leans on the fill level:
 * a little faster when the ring is fuller than the target, a little slower
 * when emptier (at most 0.5%, inaudible). That absorbs the drift between the
 * emulated clock and the card's. After an underrun it waits for the ring to
 * refill to the target before playing again, rather than limping along a few
 * frames at a time - which is what crackled: the producer delivers in small
 * pieces and the card asks for 512 frames at once. */
static int g_buffering = 1;
static double g_rpos;                     /* fractional read offset, 0..1 */

static void SDLCALL audio_cb(void *ud, Uint8 *stream, int len) {
    (void)ud;
    int16_t *out = (int16_t *)stream;
    int frames = len / 4;
    int rd = SDL_AtomicGet(&g_rd), wr = SDL_AtomicGet(&g_wr);
    int avail = wr - rd;
    g_consumed += (unsigned)frames;
    if (g_buffering && avail < AUD_TARGET) {
        for (int i = 0; i < frames; i++) {
            g_last[0] = (int16_t)(g_last[0] * 31 / 32); g_last[1] = (int16_t)(g_last[1] * 31 / 32);
            out[2 * i] = g_last[0]; out[2 * i + 1] = g_last[1];
        }
        return;
    }
    g_buffering = 0;
    double step = 1.0 + (double)(avail - AUD_TARGET) / (AUD_TARGET * 40.0);
    if (step < 0.995) step = 0.995; else if (step > 1.005) step = 1.005;
    double p = g_rpos;
    int i = 0;
    for (; i < frames; i++) {
        int ip = (int)p;
        if (ip + 1 >= avail) break;
        double f = p - ip;
        int k0 = ((rd + ip) & (AUD_RING - 1)) * 2, k1 = ((rd + ip + 1) & (AUD_RING - 1)) * 2;
        out[2 * i]     = (int16_t)(g_ring[k0]     + (g_ring[k1]     - g_ring[k0])     * f);
        out[2 * i + 1] = (int16_t)(g_ring[k0 + 1] + (g_ring[k1 + 1] - g_ring[k0 + 1]) * f);
        p += step;
    }
    if (i > 0) { g_last[0] = out[2 * i - 2]; g_last[1] = out[2 * i - 1]; }
    if (i < frames) {                             /* ran dry: fade, then rebuffer */
        g_underruns++;
        g_buffering = 1;
        for (; i < frames; i++) {
            g_last[0] = (int16_t)(g_last[0] * 31 / 32); g_last[1] = (int16_t)(g_last[1] * 31 / 32);
            out[2 * i] = g_last[0]; out[2 * i + 1] = g_last[1];
        }
    }
    int used = (int)p;
    if (used > avail) used = avail;
    g_rpos = p - used;
    SDL_AtomicSet(&g_rd, rd + used);
}

static int audio_open(void) {
    if (g_audio_state) return g_audio_state > 0;
    g_audio_state = -1;
    if (getenv("DCRECOMP_NO_AUDIO")) return 0;
    SDL_AudioSpec want, have;
    SDL_zero(want);
    want.freq = 44100;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    { const char *e = getenv("DCRECOMP_AUDIO_BUFFER");
      int b = e ? atoi(e) : 512;
      if (b < 64) b = 64; if (b > 8192) b = 8192;
      want.samples = (Uint16)b; }
    { const char *e = getenv("DCRECOMP_AUDIO_LATENCY");
      if (e && atoi(e) > 0) {
          int ms = atoi(e); if (ms > 300) ms = 300;
          AUD_TARGET = 441 * ms / 10; AUD_CEIL = AUD_TARGET * 2;
          if (AUD_CEIL > AUD_RING - 1024) AUD_CEIL = AUD_RING - 1024;
      } }
    want.callback = audio_cb;
    g_audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (!g_audio_dev) {
        printf("[AUDIO] no output device: %s\n", SDL_GetError());
        return 0;
    }
    SDL_PauseAudioDevice(g_audio_dev, 0);
    g_audio_state = 1;
    printf("[AUDIO] output open: driver %s, %d Hz, %d ch, buffer %d, target %d frames\n",
           SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "?",
           have.freq, have.channels, have.samples, AUD_TARGET);
    return 1;
}

void platform_audio_push(const int16_t *lr, int frames) {
    if (!audio_open() || frames <= 0) return;
    g_pushed += (unsigned)frames;
    int wr = SDL_AtomicGet(&g_wr), rd = SDL_AtomicGet(&g_rd);
    int fill = wr - rd;
    if (fill > AUD_CEIL) {                        /* too far ahead: drop to target */
        g_dropped += (unsigned)frames;
        if (fill - frames < AUD_TARGET) { int keep = AUD_TARGET - (fill - frames); lr += 2 * (frames - keep); frames = keep; }
        else return;
    }
    for (int i = 0; i < frames; i++) {
        int k = ((wr + i) & (AUD_RING - 1)) * 2;
        g_ring[k] = lr[2 * i]; g_ring[k + 1] = lr[2 * i + 1];
    }
    SDL_AtomicSet(&g_wr, wr + frames);
    /* DCRECOMP_AUDIODUMP=1: write the playing channels to the log every 6 s. */
    { static int on = -1; static uint64_t td;
      if (on < 0) on = getenv("DCRECOMP_AUDIODUMP") ? 1 : 0;
      uint64_t now = SDL_GetTicks64();
      if (on && now - td > 6000) { td = now; dc_aica_dump_channels(); } }
    { static uint64_t t0; uint64_t now = SDL_GetTicks64();
      if (!t0) t0 = now;
      if (getenv("DCRECOMP_AUDIOLOG") && now - t0 > 2000) {
          t0 = now;
          { extern unsigned g_clipped; extern uint64_t g_mix_max_gap_us; printf("[AUDIO] fill %d frames, underruns %u, dropped %u, pushed %u, consumed %u, clipped %u, max gap %llu ms\n", wr + frames - SDL_AtomicGet(&g_rd), g_underruns, g_dropped, g_pushed, g_consumed, g_clipped, (unsigned long long)(g_mix_max_gap_us / 1000)); g_mix_max_gap_us = 0; }
      } }
}

int platform_audio_queued_frames(void) {
    if (g_audio_state <= 0) return 0;
    return SDL_AtomicGet(&g_wr) - SDL_AtomicGet(&g_rd);
}

#endif /* HAS_SDL2 */
