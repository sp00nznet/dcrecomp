/**
 * PowerVR2 texture decoding.
 *
 * Turns a texture described by a polygon's TSP and TCW words into RGBA8888.
 * Handles twiddled and scan-order layouts, VQ, the 4bpp and 8bpp palette
 * formats, mipmaps (base level only) and the three 16-bit formats.
 * Textures are read through the 64-bit VRAM view, which this framework keeps
 * as a flat buffer.
 */
#include "hal/pvr2.h"
#include "hal/dc_hardware.h"
#include "recompiler/sh4_cpu.h"
#include <string.h>

/* Byte offset of the largest mip level, by log2(size) - for 16bpp, VQ index
 * data and palette textures respectively. */
static const uint32_t mip16[11]  = {0x6,0x8,0x10,0x30,0xB0,0x2B0,0xAB0,0x2AB0,0xAAB0,0x2AAB0,0xAAAB0};
static const uint32_t mipvq[11]  = {0x0,0x1,0x2,0x6,0x16,0x56,0x156,0x556,0x1556,0x5556,0x15556};
static const uint32_t mip8[11]   = {0x3,0x4,0x8,0x18,0x58,0x158,0x558,0x1558,0x5558,0x15558,0x55558};

static uint32_t twiddle(uint32_t x, uint32_t y, int bits) {
    uint32_t r = 0;
    for (int i = 0; i < bits; i++) {
        r |= ((y >> i) & 1u) << (2 * i);
        r |= ((x >> i) & 1u) << (2 * i + 1);
    }
    return r;
}

/* Index of texel (x,y) in a twiddled w x h texture. Non-square textures are
 * a row (or column) of square twiddled blocks. */
static uint32_t tw_index(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    uint32_t m = w < h ? w : h;
    int bits = 0; while ((1u << bits) < m) bits++;
    uint32_t blk = (x / m) + (y / m);
    return blk * m * m + twiddle(x % m, y % m, bits);
}

static inline uint32_t argb1555(uint16_t p) {
    uint32_t a = (p & 0x8000) ? 255 : 0;
    uint32_t r = (p >> 10) & 31, g = (p >> 5) & 31, b = p & 31;
    r = (r << 3) | (r >> 2); g = (g << 3) | (g >> 2); b = (b << 3) | (b >> 2);
    return r | (g << 8) | (b << 16) | (a << 24);
}
static inline uint32_t rgb565(uint16_t p) {
    uint32_t r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
    r = (r << 3) | (r >> 2); g = (g << 2) | (g >> 4); b = (b << 3) | (b >> 2);
    return r | (g << 8) | (b << 16) | 0xFF000000u;
}
static inline uint32_t argb4444(uint16_t p) {
    uint32_t a = (p >> 12) & 15, r = (p >> 8) & 15, g = (p >> 4) & 15, b = p & 15;
    return (r * 17) | ((g * 17) << 8) | ((b * 17) << 16) | ((a * 17) << 24);
}
static inline uint32_t argb8888(uint32_t p) {
    return ((p >> 16) & 0xFF) | (p & 0xFF00) | ((p & 0xFF) << 16) | (p & 0xFF000000u);
}
static uint32_t conv16(int fmt, uint16_t p) {
    switch (fmt) {
    case 0: return argb1555(p);
    case 1: return rgb565(p);
    case 2: return argb4444(p);
    default: return argb1555(p);
    }
}
static inline uint8_t clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }
static uint32_t yuv2rgb(int y, int u, int v) {
    int r = y + (11 * (v - 128)) / 8;
    int g = y - (11 * (u - 128) + 22 * (v - 128)) / 32;
    int b = y + (55 * (u - 128)) / 32;
    return clamp8(r) | (clamp8(g) << 8) | (clamp8(b) << 16) | 0xFF000000u;
}

static uint32_t pal_entry(uint32_t idx) {
    uint32_t ctrl = dc_hw_peek_reg(0x005F8108) & 3;
    uint32_t raw = dc_hw_peek_reg(0x005F9000 + (idx & 1023) * 4);
    switch (ctrl) {
    case 0: return argb1555((uint16_t)raw);
    case 1: return rgb565((uint16_t)raw);
    case 2: return argb4444((uint16_t)raw);
    default: return argb8888(raw);
    }
}

int pvr2_tex_size(uint32_t tsp, int *w, int *h) {
    *w = 8 << ((tsp >> 3) & 7);
    *h = 8 << (tsp & 7);
    return 0;
}

int pvr2_tex_decode(uint32_t tsp, uint32_t tcw, uint32_t *out) {
    const uint8_t *vram = sh4_get_vram_ptr();
    if (!vram) return -1;
    uint32_t w = 8u << ((tsp >> 3) & 7);
    uint32_t h = 8u << (tsp & 7);
    int mip   = (tcw >> 31) & 1;
    int vq    = (tcw >> 30) & 1;
    int fmt   = (tcw >> 27) & 7;
    int scan  = (tcw >> 26) & 1;
    int strd  = (tcw >> 25) & 1;
    uint32_t addr = (tcw & 0x1FFFFF) << 3;
    int lw = 0; while ((1u << lw) < w) lw++;
    const uint32_t VMASK = DC_VRAM_SIZE - 1;
#define RD8(a)  (vram[(a) & VMASK])
#define RD16(a) ((uint16_t)(RD8(a) | (RD8((a) + 1) << 8)))

    if (fmt == 5 || fmt == 6) {               /* palette */
        uint32_t base = fmt == 5 ? ((tcw >> 21) & 63) << 4 : ((tcw >> 25) & 3) << 8;
        if (mip) addr += (fmt == 5 ? mip8[lw] / 2 : mip8[lw]);
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                uint32_t i = tw_index(x, y, w, h), c;
                if (vq) {   /* palette VQ is rare; treat index data as twiddled 2x2 codes */
                    uint32_t code = RD8(addr + 2048 + tw_index(x / 2, y / 2, w / 2, h / 2));
                    uint32_t sub = ((x & 1) << 1) | (y & 1);
                    uint8_t b = RD8(addr + code * 8 + (fmt == 5 ? sub / 2 : sub));
                    c = fmt == 5 ? ((sub & 1) ? b >> 4 : b & 15) : b;
                } else if (fmt == 5) {
                    uint8_t b = RD8(addr + i / 2);
                    c = (i & 1) ? (b >> 4) : (b & 15);
                } else c = RD8(addr + i);
                out[y * w + x] = pal_entry(base + c);
            }
        return 0;
    }

    if (vq) {
        uint32_t idx = addr + 2048 + (mip ? mipvq[lw] : 0);
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                uint32_t code = RD8(idx + tw_index(x / 2, y / 2, w / 2, h / 2));
                uint32_t sub = ((x & 1) << 1) | (y & 1);
                uint16_t p = RD16(addr + code * 8 + sub * 2);
                out[y * w + x] = conv16(fmt, p);
            }
        return 0;
    }

    if (scan && !mip) {                       /* scan order */
        uint32_t stride = w;
        if (strd) { uint32_t s = (dc_hw_peek_reg(0x005F80E4) & 31) * 32; if (s) stride = s; }
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                uint32_t a = addr + (y * stride + x) * 2;
                if (fmt == 3) {               /* YUV422: UYVY pairs */
                    uint32_t pa = addr + (y * stride + (x & ~1u)) * 2;
                    int u = RD8(pa), y0 = RD8(pa + 1), v = RD8(pa + 2), y1 = RD8(pa + 3);
                    out[y * w + x] = yuv2rgb((x & 1) ? y1 : y0, u, v);
                } else out[y * w + x] = conv16(fmt, RD16(a));
            }
        return 0;
    }

    if (mip) addr += mip16[lw];
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            uint32_t i = tw_index(x, y, w, h);
            if (fmt == 3) {
                /* twiddled YUV: each 2x2 block holds two horizontal pairs */
                uint32_t i0 = tw_index(x & ~1u, y, w, h);
                uint32_t i1 = tw_index(x | 1u, y, w, h);
                int u = RD8(addr + i0 * 2), y0 = RD8(addr + i0 * 2 + 1);
                int v = RD8(addr + i1 * 2), y1 = RD8(addr + i1 * 2 + 1);
                out[y * w + x] = yuv2rgb((x & 1) ? y1 : y0, u, v);
            } else if (fmt == 4) {
                out[y * w + x] = 0xFF808080u;
            } else out[y * w + x] = conv16(fmt, RD16(addr + i * 2));
        }
    return 0;
#undef RD8
#undef RD16
}

/* VRAM bytes a texture reads (64-bit view), for change tracking. Generous:
 * mipmapped textures count every level, VQ its codebook. */
void pvr2_tex_range(uint32_t tsp, uint32_t tcw, uint32_t *start, uint32_t *len) {
    uint32_t w = 8u << ((tsp >> 3) & 7), h = 8u << (tsp & 7);
    int mip = (tcw >> 31) & 1, vq = (tcw >> 30) & 1, fmt = (tcw >> 27) & 7;
    int scan = (tcw >> 26) & 1, strd = (tcw >> 25) & 1;
    uint32_t texels = w * h, n;
    if (vq)                 n = 2048 + texels / 4;
    else if (fmt == 5)      n = texels / 2;
    else if (fmt == 6)      n = texels;
    else if (scan && strd && !mip) {
        uint32_t s = (dc_hw_peek_reg(0x005F80E4) & 31) * 32;
        n = (s ? s : w) * h * 2;
    } else                  n = texels * 2;
    if (mip) n = n * 4 / 3 + 64;
    *start = (tcw & 0x1FFFFF) << 3;
    *len = n;
}
