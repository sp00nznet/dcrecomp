/**
 * AICA sound generation: the 64 channels the sound driver programs, mixed to
 * 44.1 kHz stereo.
 *
 * Covered: PCM16, PCM8 and Yamaha ADPCM (formats 0-2, and 3 as a stream),
 * loop control, pitch (OCT/FNS), the amplitude envelope (AR/D1R/DL/D2R/RR),
 * total level, direct send level and pan, master volume, and the monitor
 * registers the driver reads back (CA, LP and the envelope state of the
 * channel selected by MSLC). Not covered: the effects DSP, LFO, the filter
 * envelope and the CD/external inputs - a channel routed only through the DSP
 * is played dry at its effect send level instead of being silent.
 */
#include "hal/aica_mix.h"
#include "recompiler/sh4_cpu.h"
#include "platform/platform.h"
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#define NCH 64

enum { EG_ATTACK, EG_DECAY1, EG_DECAY2, EG_RELEASE };

typedef struct {
    int playing;
    uint32_t base;          /* start address in sound RAM */
    uint32_t pos;           /* integer sample position, from base */
    uint32_t frac;          /* 10-bit fraction */
    int loop_end_hit;       /* LP monitor flag */
    int eg_state;
    int att;                /* envelope attenuation, 0 (loud) .. 0x3FF (silent) */
    int eg_acc;             /* sub-step accumulator */
    /* ADPCM decoder */
    int adpcm_prev, adpcm_step;
    int adpcm_loop_prev, adpcm_loop_step, adpcm_loop_saved;
    int16_t cur;            /* current decoded sample */
    uint32_t cur_pos;       /* position cur belongs to */
} Chan;

static Chan g_ch[NCH];
unsigned g_clipped;   /* samples clamped to 16 bits, for the audio log */
static const uint32_t *g_regs;   /* AICA register file, 32-bit words */

static inline uint32_t R(int ch, int off) { return g_regs[(ch * 0x80 + off) / 4] & 0xFFFF; }

/* ---- envelope -----------------------------------------------------------
 * Effective rate = 2*R (+ key scaling, ignored), 0..63. The time to cross
 * the whole 96 dB range halves every 4 rate steps; rate 0 never moves. */
static int g_eg_step_q16[64];   /* attenuation units per sample, 16.16 */
static void eg_init(void) {
    for (int r = 0; r < 64; r++) {
        if (r < 2) { g_eg_step_q16[r] = 0; continue; }
        double ms = 118200.0 * pow(2.0, -r / 4.0);          /* ~0 dB -> -96 dB */
        double samples = ms * 44.1;
        double per = 1024.0 / (samples < 1 ? 1 : samples);
        g_eg_step_q16[r] = (int)(per * 65536.0);
        if (g_eg_step_q16[r] < 1) g_eg_step_q16[r] = 1;
    }
}

static void eg_advance(Chan *c, int ch) {
    uint32_t r10 = R(ch, 0x10), r14 = R(ch, 0x14);
    int ar = r10 & 31, d1r = (r10 >> 6) & 31, d2r = (r10 >> 11) & 31;
    int dl = (r14 >> 5) & 31, rr = r14 & 31;
    int rate;
    switch (c->eg_state) {
    case EG_ATTACK:
        if (ar >= 31) { c->att = 0; c->eg_state = EG_DECAY1; return; }
        rate = ar * 2;
        c->eg_acc += g_eg_step_q16[rate] * 4;   /* attack runs faster */
        c->att -= c->eg_acc >> 16; c->eg_acc &= 0xFFFF;
        if (c->att <= 0) { c->att = 0; c->eg_state = EG_DECAY1; }
        return;
    case EG_DECAY1:
        rate = d1r * 2;
        c->eg_acc += g_eg_step_q16[rate];
        c->att += c->eg_acc >> 16; c->eg_acc &= 0xFFFF;
        if (c->att >= dl << 5) { c->att = dl << 5; c->eg_state = EG_DECAY2; }
        return;
    case EG_DECAY2:
        rate = d2r * 2;
        break;
    default:
        rate = rr * 2;
        break;
    }
    c->eg_acc += g_eg_step_q16[rate];
    c->att += c->eg_acc >> 16; c->eg_acc &= 0xFFFF;
    if (c->att >= 0x3FF) {
        c->att = 0x3FF;
        if (c->eg_state == EG_RELEASE) c->playing = 0;
    }
}

/* ---- sample fetch ------------------------------------------------------- */
static const int adpcm_scale[8] = { 230, 230, 230, 230, 307, 409, 512, 614 };

static int16_t adpcm_next(Chan *c, const uint8_t *ram, uint32_t idx) {
    uint8_t b = ram[(c->base + (idx >> 1)) & 0x1FFFFF];
    int code = (idx & 1) ? (b >> 4) : (b & 15);
    int diff = ((code & 7) * 2 + 1) * c->adpcm_step / 8;
    int s = c->adpcm_prev + ((code & 8) ? -diff : diff);
    if (s > 32767) s = 32767; else if (s < -32768) s = -32768;
    c->adpcm_prev = s;
    int st = (c->adpcm_step * adpcm_scale[code & 7]) >> 8;
    if (st < 127) st = 127; else if (st > 24576) st = 24576;
    c->adpcm_step = st;
    return (int16_t)s;
}

static int16_t fetch(Chan *c, int ch, const uint8_t *ram) {
    int fmt = (R(ch, 0x00) >> 7) & 3;
    uint32_t p = c->pos;
    switch (fmt) {
    case 0: {
        uint32_t a = (c->base + p * 2) & 0x1FFFFE;
        return (int16_t)(ram[a] | (ram[a + 1] << 8));
    }
    case 1:
        return (int16_t)((int8_t)ram[(c->base + p) & 0x1FFFFF] << 8);
    default:
        /* ADPCM is sequential: decode forward to the current position. */
        while (c->cur_pos != p + 1) {
            if (c->cur_pos == 0xFFFFFFFFu) c->cur_pos = 0;
            uint32_t lsa = R(ch, 0x08);
            if (c->cur_pos == lsa && !c->adpcm_loop_saved) {
                c->adpcm_loop_prev = c->adpcm_prev;
                c->adpcm_loop_step = c->adpcm_step;
                c->adpcm_loop_saved = 1;
            }
            c->cur = adpcm_next(c, ram, c->cur_pos);
            c->cur_pos++;
            if (c->cur_pos > p + 1) break;
        }
        return c->cur;
    }
}

static void key_on(Chan *c, int ch) {
    uint32_t r0 = R(ch, 0x00);
    c->playing = 1;
    c->base = ((r0 & 0x7F) << 16) | R(ch, 0x04);
    c->pos = 0; c->frac = 0;
    c->loop_end_hit = 0;
    c->eg_state = EG_ATTACK; c->att = 0x3FF; c->eg_acc = 0;
    c->adpcm_prev = 0; c->adpcm_step = 127; c->adpcm_loop_saved = 0;
    c->cur = 0; c->cur_pos = 0;
    if (((R(ch, 0x10)) & 31) >= 31) c->att = 0;
}

void aica_mix_keyonex(const uint32_t *regs) {
    g_regs = regs;
    for (int ch = 0; ch < NCH; ch++) {
        int kyonb = (R(ch, 0x00) >> 14) & 1;
        Chan *c = &g_ch[ch];
        if (kyonb) {
            if (!c->playing || c->eg_state == EG_RELEASE) key_on(c, ch);
        } else if (c->playing && c->eg_state != EG_RELEASE) {
            c->eg_state = EG_RELEASE;
        }
    }
}

/* ---- levels ------------------------------------------------------------- */
static void chan_gains(int ch, const Chan *c, int *gl, int *gr) {
    uint32_t r24 = R(ch, 0x24), r28 = R(ch, 0x28), r20 = R(ch, 0x20);
    int disdl = (r24 >> 8) & 15, dipan = r24 & 31;
    if (!disdl) disdl = (r20 >> 4) & 15;           /* DSP-only: play dry */
    if (!disdl) { *gl = *gr = 0; return; }
    int tl = (r28 >> 8) & 0xFF;
    /* attenuation in 1/32 dB-ish units (64 per 6 dB = factor 2) */
    double db = -(c->att * 0.09375) - tl * 0.375 - (15 - disdl) * 3.0;
    double g = pow(10.0, db / 20.0);
    double pl = 1.0, pr = 1.0;
    int pa = dipan & 15;
    if (pa) {
        double pg = pa == 15 ? 0.0 : pow(10.0, -(pa * 3.0) / 20.0);
        if (dipan & 16) pl = pg; else pr = pg;
    }
    *gl = (int)(g * pl * 4096.0);
    *gr = (int)(g * pr * 4096.0);
}

void aica_mix_generate(const uint32_t *regs, int frames) {
    static int inited = 0;
    static int16_t buf[2 * 4096];
    if (!inited) { inited = 1; eg_init(); }
    g_regs = regs;
    const uint8_t *ram = sh4_get_aica_ram_ptr();
    if (!ram) return;
    int mvol = g_regs[0x2800 / 4] & 15;
    double mg = mvol ? pow(10.0, -(15 - mvol) * 3.0 / 20.0) : 0.0;
    /* DCRECOMP_AUDIO_VOLUME: percent, default 100. Lower it if loud passages
     * clip - the mix is summed and then clamped to 16 bits. */
    static int vol = -1;
    if (vol < 0) { const char *e = getenv("DCRECOMP_AUDIO_VOLUME"); vol = e ? atoi(e) : 100;
                   if (vol < 0) vol = 0; if (vol > 200) vol = 200; }
    int mgi = (int)(mg * 4096.0 * vol / 100);

    while (frames > 0) {
        int n = frames > 4096 ? 4096 : frames;
        static int32_t acc[2 * 4096];
        memset(acc, 0, sizeof(int32_t) * 2 * (size_t)n);
        for (int ch = 0; ch < NCH; ch++) {
            Chan *c = &g_ch[ch];
            if (!c->playing) continue;
            uint32_t r18 = R(ch, 0x18);
            int oct = (r18 >> 11) & 15; if (oct & 8) oct -= 16;
            uint32_t step = (1024u + (r18 & 0x3FF));       /* 10-bit fraction */
            step = oct >= 0 ? step << oct : step >> (-oct);
            uint32_t lsa = R(ch, 0x08), lea = R(ch, 0x0C);
            int loop = (R(ch, 0x00) >> 9) & 1;
            int fmt = (R(ch, 0x00) >> 7) & 3;
            int gl = 0, gr = 0;
            for (int i = 0; i < n && c->playing; i++) {
                if ((i & 31) == 0) chan_gains(ch, c, &gl, &gr);
                int16_t s = fetch(c, ch, ram);
                acc[2 * i]     += (s * gl) >> 12;
                acc[2 * i + 1] += (s * gr) >> 12;
                eg_advance(c, ch);
                c->frac += step;
                c->pos += c->frac >> 10;
                c->frac &= 1023;
                if (c->pos >= lea && lea) {
                    c->loop_end_hit = 1;
                    if (loop || fmt == 3) {
                        c->pos = lsa + (c->pos - lea);
                        if (fmt >= 2) {
                            if (c->adpcm_loop_saved && fmt == 2) {
                                c->adpcm_prev = c->adpcm_loop_prev;
                                c->adpcm_step = c->adpcm_loop_step;
                            }
                            c->cur_pos = c->pos;     /* continue decoding from here */
                        }
                    } else {
                        c->playing = 0;
                    }
                }
            }
        }
        for (int i = 0; i < 2 * n; i++) {
            int v = (acc[i] * mgi) >> 12;
            if (v > 32767 || v < -32768) g_clipped++;
            buf[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        }
        platform_audio_push(buf, n);
        frames -= n;
    }
}

/* Monitor registers: 0x2810 (LP, SGC, EG level) and 0x2814 (CA) describe the
 * channel MSLC (0x280C bits 13:8) selects. */
uint32_t aica_mix_monitor_read(const uint32_t *regs, uint32_t off) {
    g_regs = regs;
    int ch = (g_regs[0x280C / 4] >> 8) & 63;
    Chan *c = &g_ch[ch];
    if (off == 0x2814) return c->pos & 0xFFFF;
    /* 0x2810 */
    uint32_t v = ((uint32_t)c->loop_end_hit << 15) |
                 ((uint32_t)(c->playing ? c->eg_state : EG_RELEASE) << 13) |
                 (uint32_t)(c->playing ? c->att : 0x3FF);
    c->loop_end_hit = 0;     /* LP clears when read */
    return v;
}
