/**
 * Dreamcast Hardware Abstraction Layer Implementation
 *
 * Maps Dreamcast hardware registers and subsystems to modern equivalents.
 * GPU rendering is handled via OpenGL, input via SDL2, sound via SDL2 audio.
 */

#include "hal/dc_hardware.h"
#include "hal/arm7.h"
#include "hal/pvr2.h"
#include "recompiler/sh4_cpu.h"
#include "platform/platform.h"
#include <stdlib.h>
#include <string.h>
#include "hal/aica_mix.h"
#include <stdio.h>

/* Internal hardware state */
struct DCHardware {
    /* Hardware registers (mapped 0x005F6800 - 0x005FA000) */
    uint32_t hw_regs[0x3800 / 4];

    /* System Board state */
    uint32_t sb_istnrm;    /* Normal interrupt status */
    uint32_t sb_istext;    /* External interrupt status */
    uint32_t sb_isterr;    /* Error interrupt status */

    /* PVR state */
    uint32_t pvr_fb_addr1;
    uint32_t pvr_fb_addr2;
    uint32_t pvr_render_addr;
    bool pvr_rendering;
    int frame_count;

    /* Maple (controller) state */
    MapleController controllers[4];
    bool controller_connected[4];

    /* AICA state */
    bool aica_arm_running;

    /* GD-ROM state */
    int gdrom_status;

    /* TA (Tile Accelerator) FIFO buffer */
    uint32_t ta_fifo[32];
    int ta_fifo_pos;

    /* Timing */
    uint64_t vblank_count;
    uint64_t last_vblank_time;
};

/* Register offset calculation */
static inline uint32_t hw_reg_idx(uint32_t addr) {
    if (addr >= 0x005F6800 && addr < 0x005FA000)
        return (addr - 0x005F6800) / 4;
    return 0;
}


/* Scripted input for headless runs: DCRECOMP_INPUT="START@120-125,A@300-305"
 * holds a button on controller 0 from the first frame to the last (inclusive,
 * counted in STARTRENDERs). Names: A B X Y C Z D START UP DOWN LEFT RIGHT. */
static void apply_input_script(DCHardware *hw) {
    static int parsed = 0, n = 0;
    static struct { uint32_t bit; int from, to; } ev[64];
    if (!parsed) {
        parsed = 1;
        const char *e = getenv("DCRECOMP_INPUT");
        static const struct { const char *name; uint32_t bit; } names[] = {
            {"A",CONT_A},{"B",CONT_B},{"X",CONT_X},{"Y",CONT_Y},{"C",CONT_C},
            {"Z",CONT_Z},{"D",CONT_D},{"START",CONT_START},{"UP",CONT_DPAD_UP},
            {"DOWN",CONT_DPAD_DOWN},{"LEFT",CONT_DPAD_LEFT},{"RIGHT",CONT_DPAD_RIGHT}};
        while (e && *e && n < 64) {
            char nm[16]; int a = 0, b = 0, used = 0;
            if (sscanf(e, "%15[A-Z]@%d-%d%n", nm, &a, &b, &used) < 3 || !used) break;
            for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
                if (!strcmp(nm, names[i].name)) { ev[n].bit = names[i].bit; ev[n].from = a; ev[n].to = b; n++; }
            e += used; if (*e == ',') e++;
        }
        if (n) printf("[INPUT] %d scripted presses\n", n);
    }
    if (!n) return;
    MapleController *c = &hw->controllers[0];
    for (int i = 0; i < n; i++) {
        if (hw->frame_count == ev[i].from) { c->buttons &= ~ev[i].bit; printf("[INPUT] frame %d press 0x%X\n", hw->frame_count, ev[i].bit); }
        if (hw->frame_count == ev[i].to + 1) c->buttons |= ev[i].bit;
    }
}

DCHardware* dc_hw_init(void) {
    DCHardware *hw = (DCHardware *)calloc(1, sizeof(DCHardware));
    if (!hw) return NULL;

    /* Set PVR ID (Holly chip) */
    hw->hw_regs[hw_reg_idx(PVR_ID)] = 0x17FD11DB;

    /* Default framebuffer setup (640x480) */
    hw->pvr_fb_addr1 = 0x00000000;
    hw->pvr_fb_addr2 = 0x00000000;

    /* Connect controller in port 0 */
    hw->controller_connected[0] = true;
    hw->controllers[0].buttons = 0xFFFF; /* All buttons released (active low) */
    hw->controllers[0].ltrig = 0;
    hw->controllers[0].rtrig = 0;
    hw->controllers[0].joyx = 0;
    hw->controllers[0].joyy = 0;

    printf("[HAL] Dreamcast hardware initialized\n");
    return hw;
}

void dc_hw_destroy(DCHardware *hw) {
    if (hw) {
        printf("[HAL] Hardware destroyed (frames rendered: %d)\n", hw->frame_count);
        free(hw);
    }
}

/* Polling detector state */
static uint32_t poll_last_addr = 0;
static int poll_count = 0;
static int poll_reported = 0;

uint32_t dc_hw_read32(DCHardware *hw, uint32_t addr) {
    if (!hw) return 0;

    /* Strip P2 area bits if present */
    uint32_t phys = addr & 0x1FFFFFFF;

    /* Global read counter for heartbeat */
    static uint64_t hw_read_count = 0;
    hw_read_count++;
    if ((hw_read_count & 0xFFFFFFF) == 0) {
        printf("[HEARTBEAT] %llu HW reads, last=0x%08X\n",
               (unsigned long long)hw_read_count, phys);
    }

    /* Detect polling loops */
    if (phys == poll_last_addr) {
        poll_count++;
        if (poll_count == 10 && poll_reported < 50) {
            poll_reported++;
            printf("[POLL] register 0x%08X read 10+ times\n", phys);
        }
        if (poll_count == 1000 && poll_reported < 60) {
            poll_reported++;
            printf("[POLL] register 0x%08X read 1000+ times â€” likely stuck\n", phys);
        }
    } else {
        if (poll_count >= 10 && poll_reported < 60) {
            poll_reported++;
            printf("[POLL] register 0x%08X polled %d times, moving to 0x%08X\n",
                   poll_last_addr, poll_count, phys);
        }
        poll_last_addr = phys;
        poll_count = 1;
    }

    dc_g2_retire_finished(hw);

    switch (phys) {
    case PVR_ID:
        return 0x17FD11DB;

    case PVR_REVISION:
        return 0x00000011;  /* Revision 1.1 */

    case SB_ISTNRM:
        /* VBlank is raised by sh4_poll_irq, which owns the 60Hz clock.
         * Generating it here as well gave us two competing timebases. */
        return hw->sb_istnrm;

    case SB_ISTEXT:
        return hw->sb_istext;

    case SB_ISTERR:
        return hw->sb_isterr;

    case PVR_FB_ADDR1:
        return hw->pvr_fb_addr1;

    case PVR_FB_ADDR2:
        return hw->pvr_fb_addr2;

    case 0x005F688C: { /* SB_FFST - FIFO Status (always report empty/ready) */
        static int ffst_log = 0;
        if (ffst_log < 3) { ffst_log++; printf("[FFST] returning 0\n"); }
        return 0;
    }

    case 0x005F810C: { /* SPG_STATUS - sync pulse generator status */
        /* One line per read.
         *
         * Deriving the line from the millisecond clock looks more honest but
         * is not: the value then changes once per millisecond, so it steps by
         * about 31 lines at a time and a game waiting for one particular line
         * mostly steps straight over it. ChuChu Rocket's frame loop spent
         * 300,000 reads per frame that way.
         *
         * ponytail: the line count no longer measures time, so a game that
         * counts lines to time something will be wrong. None seen yet - they
         * wait for a line or for vblank, and both arrive promptly. Frame pace
         * still comes from the 60Hz VBlank interrupt, not from here. Anchor
         * this to a microsecond clock if a game ever needs the real rate. */
    uint64_t now = platform_get_ticks_ms();
        static uint32_t line = 0;
        line = (line + 1) % 525;
        uint32_t scanline = line;
        uint32_t vsync = (scanline >= 480) ? 1 : 0;  /* VSync during lines 480-524 */
        uint32_t blank = vsync;  /* Blank during VBlank */
        uint32_t fieldnum = (uint32_t)(now / 16) & 1; /* Alternate fields */
        uint32_t result = (scanline & 0x3FF) | (fieldnum << 10) | (blank << 11) | (vsync << 13);
        static int spg_log = 0;
        static uint32_t spg_last = 0;
        if (result != spg_last && spg_log < 20) {
            spg_log++;
            printf("[SPG] scanline=%u vsync=%u blank=%u field=%u val=0x%08X\n",
                   scanline, vsync, blank, fieldnum, result);
            spg_last = result;
        }
        return result;
    }

    default:
        if (phys >= 0x005F6800 && phys < 0x005FA000) {
            return hw->hw_regs[hw_reg_idx(phys)];
        }
        break;
    }

    return 0;
}


/* ---- G2 and PVR DMA ------------------------------------------------------
 *
 * Four G2 channels (AICA, Ext1, Ext2, Dev) and the PVR channel share a layout:
 * seven registers 4 bytes apart holding the device-side address, the root-bus
 * (system RAM) address, the length, direction, trigger select, enable and
 * start. Writing 1 to start runs the transfer; hardware clears it when done
 * and raises a bit in SB_ISTNRM. A game polls the start register to wait, so
 * the clear is the part that matters - a transfer we cannot place still has to
 * finish.
 *
 * ponytail: transfers complete inside the write. Real DMA overlaps with the
 * CPU, and a game that reads the destination before polling would see it early
 * - none do, because on hardware the data is not there yet either. If timing
 * ever matters, this is where a completion deadline would go.
 */
#define DMA_OFF_DEVICE 0x00   /* device-side address (AICA RAM, VRAM, TA) */
#define DMA_OFF_ROOT   0x04   /* system RAM address */
#define DMA_OFF_LEN    0x08
#define DMA_OFF_DIR    0x0C   /* 0 = root -> device, 1 = device -> root */
#define DMA_OFF_START  0x18

/* Where a DMA address points, as a pointer into the memory we own. Returns
 * NULL for anything unmapped, and clamps `len` to what actually fits. */
static uint8_t *dma_resolve(uint32_t addr, uint32_t *len, const char **what) {
    uint32_t phys = addr & 0x1FFFFFFF;

    if (phys >= 0x00800000 && phys < 0x00A00000) {
        uint8_t *aica = sh4_get_aica_ram_ptr();
        uint32_t off = phys - 0x00800000;
        if (!aica) return NULL;
        if (off + *len > DC_AICA_SIZE) *len = DC_AICA_SIZE - off;
        *what = "AICA";
        return aica + off;
    }
    /* 0x04000000 is VRAM as the CPU sees it, 0x11000000 the TA texture path;
     * both land in the same 8MB. */
    uint32_t vram_off = 0xFFFFFFFF;
    if (phys >= 0x04000000 && phys < 0x04800000)      vram_off = phys - 0x04000000;
    else if (phys >= 0x05000000 && phys < 0x05800000) vram_off = phys - 0x05000000;
    else if (phys >= 0x11000000 && phys < 0x11800000) vram_off = phys - 0x11000000;
    if (vram_off != 0xFFFFFFFF) {
        uint8_t *vram = sh4_get_vram_ptr();
        if (!vram) return NULL;
        if (vram_off + *len > DC_VRAM_SIZE) *len = DC_VRAM_SIZE - vram_off;
        *what = "VRAM";
        return vram + vram_off;
    }
    if (phys >= DC_RAM_BASE && phys < DC_RAM_BASE + 0x01000000) {
        uint8_t *ram = sh4_get_ram_ptr();
        if (!ram) return NULL;
        *what = "RAM";
        return ram + ((phys - DC_RAM_BASE) & sh4_get_ram_mask());
    }
    return NULL;
}

/* A G2 channel that has copied its data but is not admitting to being done
 * yet. The wait is the point: a driver starts a channel and then records the
 * transfer, and clearing the start bit before it gets that far means the
 * transfer is never in its list to complete.
 *
 * The rate has to be roughly honest, because games time real work against it.
 * ChuChu Rocket locks the descriptor holding its sound driver while the upload
 * to sound RAM is in flight and only releases it from the completion
 * interrupt, then reuses that descriptor for its tone bank about three and a
 * half milliseconds later without waiting - so a transfer that pretends to
 * take longer than the hardware would is a transfer that breaks it. 4MB/s put
 * the 36KB driver upload at nearly nine milliseconds. G2 sustains well over
 * 20MB/s, which is under 1.5ms. This did not on its own fix that game, but
 * the old figure was simply wrong. */
#define G2_BYTES_PER_MS 25000

/* ...and the duration is counted in polls, not milliseconds.
 *
 * A millisecond of ours is not a millisecond of the machine's. The SH-4 side
 * is compiled, not emulated, and nothing paces it, so it covers far more game
 * work per wall-clock millisecond than the hardware would. A transfer told to
 * take one millisecond therefore finishes far later in *game* terms than it
 * ever did on a Dreamcast - and a game that starts a transfer and then does a
 * bounded amount of work before relying on it will lose that race every time.
 *
 * ChuChu Rocket does exactly that: the 36KB sound-driver upload holds its
 * descriptor locked, and the game reuses that descriptor for its tone bank
 * after a short, fixed amount of work. Measured, the completion was delivered
 * 0ms after being raised - delivery was never the problem - but the raise
 * itself waited a wall-clock millisecond, by which time the game had already
 * been past and failed.
 *
 * Polls are a better clock for this. One poll is 256 SH-4 memory accesses,
 * which on hardware is on the order of ten microseconds, so G2 moves roughly
 * this many bytes in one. It scales with what the game is doing rather than
 * with how fast the host happens to be. */
#define G2_BYTES_PER_POLL 250
static struct {
    uint32_t base;
    int      bit;
    uint64_t done_poll;
    int      busy;
} g_g2_busy[5];

static uint64_t g_g2_polls;   /* retire calls, the clock the busy period uses */

static void g2_start_busy(uint32_t base, int bit, uint32_t len) {
    /* DCRECOMP_G2_BPP overrides the rate, for bisecting a game that races its
     * own transfers. */
    static int bpp = -1;
    if (bpp < 0) { const char *e = getenv("DCRECOMP_G2_BPP");
                   bpp = e ? atoi(e) : G2_BYTES_PER_POLL;
                   if (bpp < 1) bpp = G2_BYTES_PER_POLL; }
    uint64_t polls = len / (uint32_t)bpp;
    if (polls < 1) polls = 1;
    for (int i = 0; i < 5; i++) {
        if (g_g2_busy[i].busy && g_g2_busy[i].base != base)
            continue;
        g_g2_busy[i].base = base;
        g_g2_busy[i].bit = bit;
        g_g2_busy[i].done_poll = g_g2_polls + polls;
        g_g2_busy[i].busy = 1;
        return;
    }
}

/* Called from the register read and from the interrupt poll: retire any
 * channel whose time is up, clear its start bit and raise its interrupt. */
/* Called from the tick gate in sh4_poll_irq, not from every poll - it reads
 * the clock, which is the expensive part. */
void dc_g2_retire_finished(DCHardware *hw) {
    if (!hw) return;
    uint64_t now = platform_get_ticks_ms();
    g_g2_polls++;
    for (int i = 0; i < 5; i++) {
        if (!g_g2_busy[i].busy || g_g2_polls < g_g2_busy[i].done_poll)
            continue;
        g_g2_busy[i].busy = 0;
        hw->hw_regs[hw_reg_idx(g_g2_busy[i].base + DMA_OFF_START)] = 0;
        hw->hw_regs[hw_reg_idx(g_g2_busy[i].base + DMA_OFF_LEN)] = 0;
        hw->sb_istnrm |= (1u << g_g2_busy[i].bit);
    }
}

static void run_dma(DCHardware *hw, uint32_t base, int istnrm_bit,
                    const char *name) {
    uint32_t device = hw->hw_regs[hw_reg_idx(base + DMA_OFF_DEVICE)];
    uint32_t root   = hw->hw_regs[hw_reg_idx(base + DMA_OFF_ROOT)];
    uint32_t len    = hw->hw_regs[hw_reg_idx(base + DMA_OFF_LEN)] & 0x1FFFFFFF;
    uint32_t dir    = hw->hw_regs[hw_reg_idx(base + DMA_OFF_DIR)] & 1;

    static int dma_log = 0;
    int log = dma_log < 24;

    /* The TA FIFO is a register, not memory - feed it packet by packet. */
    if (!dir && (device & 0x1FFFFFFF) >= 0x10000000
             && (device & 0x1FFFFFFF) < 0x10800000) {
        uint32_t srclen = len;
        const char *sw = "?";
        uint8_t *src = dma_resolve(root, &srclen, &sw);
        int packets = 0;
        if (src) {
            for (uint32_t off = 0; off + 32 <= srclen; off += 32) {
                pvr2_ta_write((const uint32_t *)(src + off));
                packets++;
            }
        }
        if (log) {
            dma_log++;
            printf("[%s-DMA] %d packets (%u bytes) to TA FIFO\n",
                   name, packets, len);
        }
    } else {
        uint32_t copy = len;
        const char *dw = "?", *sw = "?";
        uint8_t *devp = dma_resolve(device, &copy, &dw);
        uint8_t *rootp = dma_resolve(root, &copy, &sw);
        if (devp && rootp && copy) {
            if (dir) memcpy(rootp, devp, copy);
            else     memcpy(devp, rootp, copy);
            if (log) {
                dma_log++;
                printf("[%s-DMA] %u bytes %s 0x%08X(%s) %s 0x%08X(%s)\n",
                       name, copy, dir ? "from" : "to", device, dw,
                       dir ? "to" : "from", root, sw);
            }
        } else if (log) {
            dma_log++;
            printf("[%s-DMA] unmapped: device 0x%08X dest %s, root 0x%08X %s, len %u\n",
                   name, device, devp ? "ok" : "no", root, rootp ? "ok" : "no", len);
        }
    }

    /* The data has moved, but the channel is still busy as far as the game
     * is concerned - see the note on g2_busy. */
    g2_start_busy(base, istnrm_bit, len);
}

static int hw_write_log = 0;

/* SH4 DMAC register indices (0xFFA00000 base, 4 bytes each) */
#define DMAC_SAR2_IDX  8   /* Source Address Register ch2 (0xFFA00020) */

void dc_hw_write32(DCHardware *hw, uint32_t addr, uint32_t val) {
    if (!hw) return;

    uint32_t phys = addr & 0x1FFFFFFF;

    if (hw_write_log < 100) {
        hw_write_log++;
        printf("[HW] write32 phys=0x%08X val=0x%08X\n", phys, val);
    }
    /* Always log DMA-related writes */
    if (phys >= 0x005F7C00 && phys <= 0x005F7C18) {
        printf("[PVR-DMA] write 0x%08X = 0x%08X\n", phys, val);
    }

    /* SB_MDST - Maple DMA start/status */
    if (phys == 0x005F6C18) {
        if (val & 1) {
            uint32_t mdstar = hw->hw_regs[hw_reg_idx(0x005F6C04)];
            dc_maple_dma(hw, mdstar);
            hw->hw_regs[hw_reg_idx(0x005F6C18)] = 0;
            hw->sb_istnrm |= (1 << 12); /* Maple DMA complete */
        }
        return;
    }

    switch (phys) {
    case PVR_SOFTRESET:
        if (val & 1) {
            printf("[PVR] Soft reset\n");
        }
        break;

    case PVR_STARTRENDER:
        hw->pvr_rendering = true;
        hw->frame_count++;
        { static int fl = -1; if (fl < 0) fl = getenv("DCRECOMP_FRAMELOG") ? 1 : 0;
        if (hw->frame_count <= 3 || fl) {
            int pkts, verts, polys;
            pvr2_ta_get_stats(&pkts, &verts, &polys);
            printf("[PVR] STARTRENDER frame %d: %d packets, %d verts, %d polys\n",
                   hw->frame_count, pkts, verts, polys);
        } }
        /* Render submitted geometry via OpenGL */
        { static int skip = -1; if (skip < 0) skip = getenv("DCRECOMP_NO_RENDER") ? 1 : 0;
          if (!skip) pvr2_render_frame(); }

        /* Take the picture before the swap, while the frame is still the back
         * buffer. */
        { static const char *shot = NULL; static long want = 0; static long n = 0;
          static int checked = 0;
          if (!checked) {
              checked = 1;
              shot = getenv("DCRECOMP_SCREENSHOT");
              const char *w = getenv("DCRECOMP_SCREENSHOT_FRAME");
              want = w ? atol(w) : 1;
          }
          if (shot && ++n == want) {
              pvr2_screenshot(shot);
              shot = NULL;
          } }
        platform_swap_buffers();
        pvr2_ta_reset();
        /* Poll input events to keep window responsive */
        platform_poll_events(hw);
        apply_input_script(hw);
        /* DCRECOMP_AICADUMP_FRAME=N[:path]: write sound RAM at frame N. */
        { static int want = -2; static const char *path;
          if (want == -2) { const char *e = getenv("DCRECOMP_AICADUMP_FRAME"); want = e ? atoi(e) : -1;
                            path = e && strchr(e, ':') ? strchr(e, ':') + 1 : "aica_dump.bin"; }
          if (want > 0 && hw->frame_count == want) {
              FILE *f = fopen(path, "wb");
              if (f) { fwrite(sh4_get_aica_ram_ptr(), 1, 2 * 1024 * 1024, f); fclose(f);
                       printf("[AICA] sound RAM written to %s at frame %d\n", path, want); } } }
        /* Signal render complete via interrupt */
        { static unsigned frames = 0; static uint64_t t0 = 0;
          uint64_t now = platform_get_ticks_ms();
          if (!t0) t0 = now;
          if (++frames % 60 == 0)
              printf("[FRAME] %u rendered, %.1f fps\n", frames,
                     frames * 1000.0 / (double)(now - t0 + 1)); }
        hw->sb_istnrm |= (1 << 0) | (1 << 1) | (1 << 2); /* render done: video, isp, tsp */
        hw->pvr_rendering = false;
        break;

    case PVR_FB_ADDR1:
        hw->pvr_fb_addr1 = val;
        break;

    case PVR_FB_ADDR2:
        hw->pvr_fb_addr2 = val;
        break;

    case PVR_FB_RENDER:
        hw->pvr_render_addr = val;
        break;

    case SB_ISTNRM:
        /* Writing 1 bits clears them */
        hw->sb_istnrm &= ~val;
        break;

    case SB_ISTEXT:
        hw->sb_istext &= ~val;
        break;

    case SB_ISTERR:
        hw->sb_isterr &= ~val;
        break;

    case AICA_ARM_RESET:
        hw->aica_arm_running = !(val & 1);
        printf("[AICA] ARM %s\n", hw->aica_arm_running ? "started" : "reset");
        break;

    case TA_LIST_INIT:
        hw->ta_fifo_pos = 0;
        pvr2_ta_reset();
        break;

    /* G2 channels: AICA, Ext1, Ext2, Dev - and the PVR channel. */
    case 0x005F7818: if (val & 1) run_dma(hw, 0x005F7800, 15, "AICA"); return;
    case 0x005F7838: if (val & 1) run_dma(hw, 0x005F7820, 16, "EXT1"); return;
    case 0x005F7858: if (val & 1) run_dma(hw, 0x005F7840, 17, "EXT2"); return;
    case 0x005F7878: if (val & 1) run_dma(hw, 0x005F7860, 18, "DEV");  return;

    case SB_C2DST:
        if (val & 1) {
            /* CH2-DMA: SH4 DMAC Channel 2 â†’ PVR (TA FIFO or VRAM)
             * Source: SH4 DMAC SAR2 register (system RAM address)
             * Dest:   SB_C2DSTAT (PVR address, default 0x10000000 = TA FIFO)
             * Length: SB_C2DLEN */
            uint32_t c2d_dest = hw->hw_regs[hw_reg_idx(SB_C2DSTAT)];
            uint32_t c2d_len  = hw->hw_regs[hw_reg_idx(SB_C2DLEN)];
            uint32_t c2d_src  = sh4_get_dmac_reg(DMAC_SAR2_IDX);
            uint32_t ram_mask = sh4_get_ram_mask();

            static int ch2_log = 0;
            if (ch2_log < 20) {
                ch2_log++;
                printf("[CH2-DMA] TRIGGER: src=0x%08X dest=0x%08X len=%u\n",
                       c2d_src, c2d_dest, c2d_len);
            }

            if (c2d_len > 0) {
                uint8_t *ram = sh4_get_ram_ptr();
                if (ram) {
                    uint32_t src_offset = (c2d_src & 0x1FFFFFFF) & ram_mask;
                    uint32_t dest_phys = c2d_dest & 0x1FFFFFFF;

                    if (dest_phys >= 0x10000000 && dest_phys < 0x10800000) {
                        /* DMA to TA FIFO â€” send as 32-byte packets */
                        int packets = 0;
                        for (uint32_t off = 0; off + 32 <= c2d_len; off += 32) {
                            const uint32_t *pkt = (const uint32_t *)(ram + ((src_offset + off) & ram_mask));
                            pvr2_ta_write(pkt);
                            packets++;
                        }
                        if (ch2_log <= 20) {
                            printf("[CH2-DMA] Sent %d packets (%u bytes) to TA FIFO\n",
                                   packets, c2d_len);
                        }
                    } else if (dest_phys >= 0x11000000 && dest_phys < 0x12000000) {
                        /* DMA to TA texture path â†’ VRAM write */
                        uint8_t *vram = sh4_get_vram_ptr();
                        if (vram) {
                            uint32_t vram_offset = dest_phys - 0x11000000;
                            uint32_t copy_len = c2d_len;
                            if (vram_offset + copy_len > DC_VRAM_SIZE)
                                copy_len = DC_VRAM_SIZE - vram_offset;
                            memcpy(vram + vram_offset, ram + src_offset, copy_len); sh4_vram_dirty(vram_offset, copy_len);
                            if (ch2_log <= 20)
                                printf("[CH2-DMA] Texture upload: %u bytes to VRAM[0x%06X]\n",
                                       copy_len, vram_offset);
                        }
                    } else if (dest_phys >= DC_VRAM_BASE && dest_phys < DC_VRAM_BASE + DC_VRAM_SIZE) {
                        /* DMA to VRAM (direct) */
                        uint8_t *vram = sh4_get_vram_ptr();
                        if (vram) {
                            uint32_t vram_offset = dest_phys - DC_VRAM_BASE;
                            uint32_t copy_len = c2d_len;
                            if (vram_offset + copy_len > DC_VRAM_SIZE)
                                copy_len = DC_VRAM_SIZE - vram_offset;
                            memcpy(vram + vram_offset, ram + src_offset, copy_len); sh4_vram_dirty(vram_offset, copy_len);
                            if (ch2_log <= 20)
                                printf("[CH2-DMA] Direct VRAM: %u bytes to VRAM[0x%06X]\n",
                                       copy_len, vram_offset);
                        }
                    } else {
                        if (ch2_log <= 20)
                            printf("[CH2-DMA] Unknown dest 0x%08X (len=%u)\n",
                                   c2d_dest, c2d_len);
                    }
                }
            }

            /* Update SB_C2DSTAT to reflect end position */
            hw->hw_regs[hw_reg_idx(SB_C2DSTAT)] = c2d_dest + c2d_len;
            hw->hw_regs[hw_reg_idx(SB_C2DLEN)] = 0;
            hw->sb_istnrm |= (1 << 19); /* CH2-DMA complete interrupt */
            hw->hw_regs[hw_reg_idx(SB_C2DST)] = 0;
            /* The SH-4 side of the transfer finishes too: DMAC channel 2 has
             * moved everything (DMATCR2 = 0) and flags Transfer End in CHCR2.
             * Kamui's completion handler clears TE, and libraries that poll
             * the DMAC instead of waiting for the interrupt look at both. */
            sh4_set_dmac_reg(10, 0);                                   /* DMATCR2 */
            sh4_set_dmac_reg(11, sh4_get_dmac_reg(11) | 2u);           /* CHCR2.TE */
        }
        break;

    case SB_SDST:
        if (val & 1) {
            /* Sort-DMA: system RAM â†’ TA with sorting */
            uint32_t sd_tag  = hw->hw_regs[hw_reg_idx(SB_SDSTAG)];
            uint32_t sd_star = hw->hw_regs[hw_reg_idx(SB_SDSTAR)];
            uint32_t sd_len  = hw->hw_regs[hw_reg_idx(SB_SDLEN)];
            uint32_t sd_dir  = hw->hw_regs[hw_reg_idx(SB_SDDIR)];
            printf("[SORT-DMA] TRIGGER: tag=0x%08X star=0x%08X len=%u dir=%u\n",
                   sd_tag, sd_star, sd_len, sd_dir);
            if (sd_dir == 0 && sd_len > 0) {
                uint8_t *ram = sh4_get_ram_ptr();
                if (ram) {
                    /* Sort-DMA uses a table of pointers (sort table) to
                     * traverse linked list entries and send to TA in sorted order.
                     * For now, do a simple linear DMA from sd_star to TA. */
                    uint32_t ram_offset = sd_star & 0x00FFFFFF;
                    int packets = 0;
                    for (uint32_t off = 0; off + 32 <= sd_len; off += 32) {
                        const uint32_t *pkt = (const uint32_t *)(ram + ram_offset + off);
                        pvr2_ta_write(pkt);
                        packets++;
                    }
                    printf("[SORT-DMA] Sent %d packets (%u bytes) to TA\n",
                           packets, sd_len);
                }
            }
            hw->sb_istnrm |= (1 << 20); /* Sort-DMA complete */
            hw->hw_regs[hw_reg_idx(SB_SDST)] = 0;
        }
        break;

    /* SB_MDST handled above the switch via if-check */

    case SB_PDST:
        if (val & 1) {
            /* PVR DMA trigger - transfer data from system RAM to TA FIFO */
            uint32_t pvr_addr = hw->hw_regs[hw_reg_idx(SB_PDSTAP)];
            uint32_t sys_addr = hw->hw_regs[hw_reg_idx(SB_PDSTAR)];
            uint32_t length   = hw->hw_regs[hw_reg_idx(SB_PDLEN)];
            uint32_t dir      = hw->hw_regs[hw_reg_idx(SB_PDDIR)];
            printf("[PVR-DMA] TRIGGER: sys=0x%08X pvr=0x%08X len=%u dir=%u\n",
                   sys_addr, pvr_addr, length, dir);
            if (dir == 0 && length > 0) {
                /* DMA to PVR (TA FIFO or VRAM) */
                uint8_t *ram = sh4_get_ram_ptr();
                if (ram) {
                    /* System address needs P1/P2 strip */
                    uint32_t ram_offset = sys_addr & 0x00FFFFFF;
                    uint32_t bytes = length;
                    int packets = 0;
                    if (pvr_addr >= 0x10000000 && pvr_addr < 0x10800000) {
                        /* DMA to TA FIFO - send as 32-byte packets */
                        for (uint32_t off = 0; off + 32 <= bytes; off += 32) {
                            const uint32_t *pkt = (const uint32_t *)(ram + ram_offset + off);
                            pvr2_ta_write(pkt);
                            packets++;
                        }
                        printf("[PVR-DMA] Sent %d packets (%u bytes) to TA FIFO\n",
                               packets, bytes);
                    } else {
                        printf("[PVR-DMA] Non-TA destination 0x%08X (len=%u) - TODO\n",
                               pvr_addr, bytes);
                    }
                }
            }
            /* Signal DMA complete */
            hw->sb_istnrm |= (1 << 11); /* PVR-DMA complete */
            hw->hw_regs[hw_reg_idx(SB_PDST)] = 0; /* Clear start bit */
        }
        break;

    default:
        if (phys >= 0x005F6800 && phys < 0x005FA000) {
            hw->hw_regs[hw_reg_idx(phys)] = val;
        }
        /* TA FIFO writes (0x10000000 - 0x107FFFFF)
         * Direct word-by-word writes accumulate into 32-byte packets.
         * NOTE: Only process if TA list has been initialized (ta_fifo_pos >= 0).
         * Scattered writes to random offsets are likely VRAM/texture ops, not TA. */
        if (phys >= 0x10000000 && phys < 0x10800000) {
            static int ta_direct_count = 0;
            ta_direct_count++;
            if (ta_direct_count <= 5) {
                printf("[TA-DIRECT] word #%d to 0x%08X val=0x%08X (fifo_pos=%d)\n",
                       ta_direct_count, phys, val, hw->ta_fifo_pos);
            } else if (ta_direct_count == 1000) {
                printf("[TA-DIRECT] 1000 direct writes to TA range (suppressing)\n");
            }
            /* Accumulate into FIFO and dispatch 32-byte packets */
            hw->ta_fifo[hw->ta_fifo_pos & 7] = val;
            hw->ta_fifo_pos++;
            if ((hw->ta_fifo_pos & 7) == 0) {
                pvr2_ta_write(hw->ta_fifo);
            }
        }
        break;
    }
}

/* ========== PVR GPU ========== */

void dc_pvr_init(DCHardware *hw) {
    printf("[PVR] PowerVR2 initialized\n");
    hw->pvr_rendering = false;
    hw->frame_count = 0;
}

void dc_pvr_start_render(DCHardware *hw) {
    hw->pvr_rendering = true;
    hw->frame_count++;
}

void dc_pvr_submit_vertex(DCHardware *hw, const PVRVertex *vtx) {
    (void)hw;
    (void)vtx;
    /* TODO: Buffer vertex for rendering via OpenGL */
}

void dc_pvr_begin_list(DCHardware *hw, PVRListType type) {
    (void)hw;
    (void)type;
    /* TODO: Begin polygon list submission */
}

void dc_pvr_end_list(DCHardware *hw) {
    (void)hw;
    /* TODO: End polygon list */
}

/* ---- AICA registers ----------------------------------------------------
 *
 * 0x00700000-0x00707FFF. Mostly channel state the ARM7 owns; the one that
 * matters to us is 0x00702C00, whose bit 0 holds that processor in reset. */
#define AICA_REG_SIZE   0x8000
#define AICA_ARM_RESET_OFF  0x2C00

/* The AICA has an interrupt controller of its own. SCI* is the ARM's side and
 * MCI* the SH-4's, both using the same bit numbering. The driver reports a
 * command finished by raising a bit in MCIPD, which reaches the SH-4 as the G2
 * AICA interrupt - that reply is the thing a game sits waiting for. */
#define AICA_TIMER_A    0x2890
#define AICA_TIMER_B    0x2894
#define AICA_TIMER_C    0x2898
#define AICA_SCIEB      0x289C
#define AICA_SCIPD      0x28A0
#define AICA_SCIRE      0x28A4
#define AICA_MCIEB      0x28B4
#define AICA_MCIPD      0x28B8
#define AICA_MCIRE      0x28BC
#define AICA_SCILV0     0x28A8
#define AICA_SCILV1     0x28AC
#define AICA_SCILV2     0x28B0
#define AICA_INTREQ     0x2D00
#define AICA_INTCLEAR   0x2D04
#define AICA_INT_TIMER_A  6

static unsigned g_timer_a_fires;   /* Timer A overflows, ever */
static unsigned g_aica_keyons;   /* channels actually started, ever */
static uint32_t g_aica_regs[AICA_REG_SIZE / 4];
static ARM7     g_arm7;
static bool     g_arm7_wired;

static uint32_t *aica_reg(uint32_t off) {
    return &g_aica_regs[(off & (AICA_REG_SIZE - 1)) / 4];
}

/* Timer A counts the AICA's 44.1kHz sample clock - 44.1 samples per
 * millisecond - and it does that whether or not the processor beside it is
 * getting any work done. Driving it from the microsecond clock keeps the two
 * independent, which is how the hardware is: an earlier version advanced it
 * from instructions retired, and then a processor running at a fifth of its
 * clock got a timer running at a fifth of its rate.
 *
 * The millisecond clock is no good for this. On Windows it is GetTickCount64
 * and moves in 15.6ms steps, so a timer driven off it fires sixty-odd times a
 * second at best. ChuChu Rocket's driver programs Timer A for a thousand and
 * counts those interrupts to sequence its own initialisation.
 *
 * A period can be as short as 44 samples, so catching up across a long gap
 * means several overflows; the driver only sees one interrupt for them, which
 * is what the hardware would do too - SCIPD is a bit, not a count. */
uint64_t g_mix_max_gap_us;   /* longest gap between mixer updates, for the audio log */

static void aica_advance_timer_a(void) {
    static uint64_t last_us;
    static uint64_t acc;      /* microseconds x 441, not yet turned into samples */

    uint64_t now_us = platform_get_ticks_us();
    if (!last_us) { last_us = now_us; return; }

    /* Keep the remainder in sample units. Converting it back to microseconds
     * with integer division (10000/441 = 22, not 22.68) dropped a little time
     * on every call; called every few microseconds, the clock ran ~3% fast and
     * the audio ring had to throw the surplus away - an audible click each
     * time. */
    { uint64_t gap = now_us - last_us; if (gap > g_mix_max_gap_us) g_mix_max_gap_us = gap; }
    acc += (now_us - last_us) * 441;
    last_us = now_us;
    uint32_t samples = (uint32_t)(acc / 10000);
    if (!samples)
        return;
    acc -= (uint64_t)samples * 10000;
    /* The channels play off the same sample clock. A long gap (a breakpoint,
     * a stall) is not worth more than a second; the audio ring drops what
     * would put it too far ahead anyway. */
    aica_mix_generate(g_aica_regs, samples > 44100 ? 44100 : (int)samples);

    uint32_t *ta = aica_reg(AICA_TIMER_A);
    /* Prescaler remainder carried too, for the same reason. */
    static uint32_t pre_acc;
    int ps = (*ta >> 8) & 7;
    pre_acc += samples;
    uint32_t ticks = pre_acc >> ps;
    pre_acc &= (1u << ps) - 1;
    uint32_t count = (*ta & 0xFF) + ticks;
    if (count > 0xFF) {
        g_timer_a_fires++;
        *aica_reg(AICA_SCIPD) |= 1u << AICA_INT_TIMER_A;
        arm7_set_fiq(&g_arm7, (*aica_reg(AICA_SCIPD) & *aica_reg(AICA_SCIEB)) != 0);
        count &= 0xFF;
    }
    *ta = (*ta & ~0xFFu) | count;
}

/* FIQ tracks pending-and-enabled continuously: the driver clears SCIPD through
 * SCIRE and expects the line to drop with it. */
static void aica_refresh_fiq(void) {
    arm7_set_fiq(&g_arm7, (*aica_reg(AICA_SCIPD) & *aica_reg(AICA_SCIEB)) != 0);
}

/* The three SCILV registers are bit-planes, not values: for pending interrupt
 * N, its priority level is bit N of each, low plane first. The driver's FIQ
 * handler reads that level out of INTRequest to decide what actually fired, so
 * a handler that always reads zero has nothing to dispatch on and spins. */
static uint32_t aica_int_level(void) {
    uint32_t pending = g_aica_regs[AICA_SCIPD / 4] & g_aica_regs[AICA_SCIEB / 4];
    if (!pending)
        return 0;
    int n = 0;
    while (!(pending & (1u << n)))
        n++;
    return ((g_aica_regs[AICA_SCILV0 / 4] >> n) & 1) |
           (((g_aica_regs[AICA_SCILV1 / 4] >> n) & 1) << 1) |
           (((g_aica_regs[AICA_SCILV2 / 4] >> n) & 1) << 2);
}

uint32_t dc_aica_reg_read(uint32_t off) {
    off &= AICA_REG_SIZE - 1;
    if (off == AICA_INTREQ)
        return aica_int_level();
    if (off == 0x2810 || off == 0x2814)
        return aica_mix_monitor_read(g_aica_regs, off);
    return g_aica_regs[off / 4];
}

/* Set while the sound processor is the one running, so the trace below can say
 * which side of the mailbox a write came from. */
static int g_in_arm7;

void dc_aica_reg_write(uint32_t off, uint32_t val) {
    off &= AICA_REG_SIZE - 1;

    /* Channel registers are 64 blocks of 0x80 below 0x2000. Bit 15 of a
     * block's first word is KEY_ON_EX: writing it with bit 14 set starts the
     * channel playing. If nothing here ever fires, there is nothing to mix. */
    if (off < 0x2000 && (off & 0x7F) == 0 && (val & 0x8000)) {
        if (val & 0x4000 && ++g_aica_keyons == 1)
            printf("[AICA] first channel started - the driver is playing something\n");
        static int keyons;
        static int on = -1;
        if (on < 0) on = getenv("DCRECOMP_AICATRACE") ? 1 : 0;
        if (on && keyons < 24) {
            uint32_t ch = off >> 7;
            uint32_t sa = ((val & 0x7F) << 16) | (g_aica_regs[(off + 4) / 4] & 0xFFFF);
            printf("[AICA] ch%02u KEY%s  fmt=%u loop=%u start=%06X "
                   "lsa=%04X lea=%04X\n",
                   ch, (val & 0x4000) ? "ON " : "OFF",
                   (val >> 7) & 3, (val >> 9) & 1, sa,
                   g_aica_regs[(off + 8) / 4] & 0xFFFF,
                   g_aica_regs[(off + 12) / 4] & 0xFFFF);
            keyons++;
        }
    }

    if (off >= 0x2800 && off <= 0x2D10) {
        static int traced;
        static int on = -1;
        if (on < 0) on = getenv("DCRECOMP_AICATRACE") ? 1 : 0;
        if (on && traced < 60) {
            printf("[AICA] %s writes %04X = %08X\n",
                   g_in_arm7 ? "driver" : "SH-4 ", off, val);
            traced++;
        }
    }
    uint32_t prev = g_aica_regs[off / 4];
    g_aica_regs[off / 4] = val;
    /* KYONEX (bit 15 of any channel's first word) applies every channel's
     * KYONB at once; it is a trigger, not state. */
    if (off < 0x2000 && (off & 0x7F) == 0 && (val & 0x8000)) {
        g_aica_regs[off / 4] = val & ~0x8000u;
        aica_mix_keyonex(g_aica_regs);
    }

    if (off == AICA_ARM_RESET_OFF && (prev & 1) && !(val & 1)) {
        /* Released. The driver the game uploaded into sound RAM starts running
         * for real, on the processor it was built for. */
        if (!g_arm7_wired) {
            arm7_init(&g_arm7, sh4_get_aica_ram_ptr(), 2 * 1024 * 1024);
            g_arm7_wired = true;
        }
        arm7_set_reset(&g_arm7, false);
        printf("[AICA] sound processor released - running its driver\n");
        sh4_aica_arm_released();
    } else if (off == AICA_ARM_RESET_OFF && (val & 1)) {
        arm7_set_reset(&g_arm7, true);
    } else if (off == AICA_SCIRE) {
        static int acks;
        if (getenv("DCRECOMP_ARM7") && acks < 8) {
            printf("[ARM7] driver acknowledges SCIPD bits %04X (pending %04X)%s\n",
                   val, *aica_reg(AICA_SCIPD),
                   ++acks == 8 ? " - servicing normally, quietening" : "");
        }
        *aica_reg(AICA_SCIPD) &= ~val;      /* SCIPD clears through SCIRE */
        aica_refresh_fiq();
    } else if (off == AICA_INTCLEAR) {
        aica_refresh_fiq();
    } else if (off == AICA_MCIRE) {
        *aica_reg(AICA_MCIPD) &= ~val;
    } else if (off == AICA_SCIPD || off == AICA_SCIEB) {
        if (off == AICA_SCIEB && getenv("DCRECOMP_ARM7"))
            printf("[ARM7] driver enables SCIEB=%04X  timers A=%04X B=%04X C=%04X\n",
                   val, *aica_reg(AICA_TIMER_A), *aica_reg(AICA_TIMER_B),
                   *aica_reg(AICA_TIMER_C));
        aica_refresh_fiq();
    } else if (off == AICA_MCIPD && (val & *aica_reg(AICA_MCIEB))) {
        /* The driver answering the SH-4. This is an *external* interrupt -
         * SB_ISTEXT bit 1, summarised into SB_ISTNRM bit 30 - the same shape
         * as the GD-ROM's completion signal above.
         *
         * It was wired to SB_ISTNRM bit 15 before, which is the G2 channel-0
         * DMA-end bit and belongs to the transfer, not the chip. Nothing the
         * game does clears bit 15 on its behalf, so raising it there stalled
         * the SH-4 in its handler and had to be kept behind a switch. On the
         * external line the game's own dispatcher acknowledges it. */
        dc_hw_signal_aica(sh4_get_hardware());
    }
}

void dc_aica_dump_channels(void) { aica_mix_dump(g_aica_regs); }

uint32_t dc_hw_get_istnrm(DCHardware *hw) {
    return hw ? hw->sb_istnrm : 0;
}

uint32_t dc_hw_get_istext(DCHardware *hw) {
    return hw ? hw->sb_istext : 0;
}

int dc_hw_frame_count(void) {
    DCHardware *hw = sh4_get_hardware();
    return hw ? hw->frame_count : 0;
}

uint32_t dc_hw_peek_reg(uint32_t addr) {
    DCHardware *hw = sh4_get_hardware();
    if (!hw || addr < 0x005F6800 || addr >= 0x005FA000) return 0;
    return hw->hw_regs[hw_reg_idx(addr)];
}

void dc_hw_raise_istnrm(int bit) {
    DCHardware *hw = sh4_get_hardware();
    if (hw)
        hw->sb_istnrm |= (1u << bit);
}

void dc_pvr_wait_vblank(DCHardware *hw) {
    hw->vblank_count++;

    /* Scan out whatever is in the framebuffer. A game fills VRAM either through
     * the tile accelerator or by writing it directly, and until it reaches its
     * render loop only the latter has happened - so presenting here is what
     * makes early frames visible at all. */
    static int nopresent = -1;
    if (nopresent < 0) nopresent = getenv("DCRECOMP_NO_PRESENT") ? 1 : 0;
    if (!nopresent && !pvr2_ta_has_drawn() &&
        pvr2_present_framebuffer(hw->pvr_fb_addr1,
                                 hw->hw_regs[hw_reg_idx(PVR_FB_R_CTRL)],
                                 DC_SCREEN_W, DC_SCREEN_H) > 0)
        platform_swap_buffers();
    platform_poll_events(hw);
    /* Set VBLANK interrupt */
    hw->sb_istnrm |= (1 << 3); /* VBlank-IN */
}

/* ========== Maple (Controllers) ========== */

void dc_maple_init(DCHardware *hw) {
    printf("[MAPLE] Controller bus initialized\n");
    hw->controller_connected[0] = true;
}

void dc_maple_poll(DCHardware *hw) {
    /* TODO: Read from SDL2 game controller */
    /* For now, controllers maintain their current state */
    (void)hw;
}

/* Process Maple DMA command table */
void dc_maple_dma(DCHardware *hw, uint32_t mdstar) {
    uint8_t *ram = sh4_get_ram_ptr();
    if (!ram) return;

    uint32_t addr = mdstar & 0x1FFFFFFF;
    bool last = false;
    int cmd_count = 0;
    static int maple_log = 0;

    while (!last && cmd_count < 32) {
        cmd_count++;

        /* Read DMA descriptor */
        uint32_t header_1 = *(uint32_t *)(ram + (addr & 0x01FFFFFF));
        uint32_t header_2 = *(uint32_t *)(ram + ((addr + 4) & 0x01FFFFFF)) & 0x1FFFFFE0;

        last = (header_1 >> 31) & 1;
        uint32_t plen = (header_1 & 0xFF) + 1;  /* length in 32-bit words */
        uint32_t maple_op = (header_1 >> 8) & 7;
        uint32_t bus = (header_1 >> 16) & 3;

        if (maple_op == 0) {
            /* MP_Start - process Maple frame */
            uint32_t *p_data = (uint32_t *)(ram + ((addr + 8) & 0x01FFFFFF));
            uint32_t frame_header = p_data[0];
            uint32_t command = frame_header & 0xFF;
            uint32_t reci = (frame_header >> 8) & 0xFF;
            uint32_t port = reci >> 6;

            /* Response destination */
            uint32_t *resp = (uint32_t *)(ram + (header_2 & 0x01FFFFFF));

            if (maple_log < 40) {
                maple_log++;
                printf("[MAPLE] bus=%u cmd=0x%02X port=%u reci=0x%02X resp_before=0x%08X resp_addr=0x%08X\n",
                       bus, command, port, reci, resp[0], header_2);
            }

            /* Maple response: byte0=response_code, byte1=src, byte2=dst, byte3=len_words */
            uint32_t src_addr = reci;
            uint32_t dst_addr = (frame_header >> 16) & 0xFF;
            uint8_t *resp_bytes = (uint8_t *)resp;
            uint8_t *in_bytes = (uint8_t *)p_data;

            /* Check if port has a connected device */
            bool has_device = (port < 4) && hw->controller_connected[port];

            /* Non-main-unit subdevices (reci & 0x1F != 0) or no device â†’ -1 */
            if (!has_device || (reci & 0x1F) != 0) {
                resp[0] = (uint32_t)-1;
            } else {
                MapleController *ctrl = &hw->controllers[port];
                switch (command) {
                case 0x01: { /* MDC_DeviceRequest - get device info */
                    /* MDRS_DeviceStatus (0x05), 28 words of device info */
                    resp[0] = 0x05 | (src_addr << 8) | (dst_addr << 16) | (0x1C << 24);
                    /* Function types: controller (bit 0) */
                    resp[1] = 0x01000000; /* ft0 = Controller */
                    resp[2] = 0x00000000; /* ft1 = none */
                    resp[3] = 0x00000000; /* ft2 = none */
                    /* Function definition block 0: controller capabilities
                     * Bits[31:24] = 0xFF = all standard buttons
                     * Bits[23:20] = 0x0  = R trigger present
                     * Bits[19:16] = 0x6  = L trigger + analog axes */
                    resp[4] = 0xFE060000;
                    resp[5] = 0x00000000;
                    resp[6] = 0x00000000;
                    /* Product name (30 bytes) + license (60 bytes) + current */
                    memset(&resp[7], 0x20, 84);
                    memcpy(&resp[7], "Dreamcast Controller          ", 30);
                    memcpy(&resp[15], "Produced By or Under License From SEGA ENTERPRISES,LTD.   ", 58);
                    resp[29] = 0x01AE; /* standby 430mA / max 430mA */
                    break;
                }

                case 0x03: /* MDC_DeviceReset */
                    resp[0] = 0x07 | (src_addr << 8) | (dst_addr << 16) | (0x00 << 24);
                    break;

                case 0x05: /* MDC_AllStatusReq */
                    resp[0] = 0x07 | (src_addr << 8) | (dst_addr << 16) | (0x00 << 24);
                    break;

                case 0x09: { /* MDC_GetCondition */
                    /* Request data[1] = function type to query */
                    uint32_t func_type = p_data[1];
                    if ((func_type & 0x01000000) || func_type == 0x01) {
                        /* Controller condition: 3 data words */
                        resp[0] = 0x08 | (src_addr << 8) | (dst_addr << 16) | (0x03 << 24);
                        resp[1] = 0x01000000; /* ft = Controller */
                        /* Condition data word 1:
                         * bits[15:0] = buttons (active LOW - 0xFFFF = all released)
                         * bits[23:16] = R trigger (0-255)
                         * bits[31:24] = L trigger (0-255) */
                        resp[2] = (uint32_t)ctrl->buttons
                                | ((uint32_t)ctrl->rtrig << 16)
                                | ((uint32_t)ctrl->ltrig << 24);
                        /* Condition data word 2:
                         * bits[7:0]   = joystick X (0=left, 128=center, 255=right)
                         * bits[15:8]  = joystick Y (0=up, 128=center, 255=down)
                         * bits[23:16] = joy2 X
                         * bits[31:24] = joy2 Y */
                        resp[3] = (uint32_t)(uint8_t)(ctrl->joyx + 128)
                                | ((uint32_t)(uint8_t)(ctrl->joyy + 128) << 8)
                                | ((uint32_t)(uint8_t)(ctrl->joy2x + 128) << 16)
                                | ((uint32_t)(uint8_t)(ctrl->joy2y + 128) << 24);
                    } else {
                        resp[0] = (uint32_t)-1; /* Unknown function type */
                    }
                    break;
                }

                /* === Naomi JVS commands (0x80+) === */
                case 0x80: { /* MDC_JVSUploadFirmware */
                    uint8_t sum = 0;
                    for (uint32_t i = 4; i < plen * 4; i++)
                        sum += in_bytes[i];
                    resp[0] = 0x80 | (src_addr << 8) | (dst_addr << 16) | (0x01 << 24);
                    resp[1] = (uint32_t)sum;
                    resp[2] = 0x07 | (src_addr << 8) | (dst_addr << 16) | (0x00 << 24);
                    break;
                }

                case 0x82: { /* MDC_JVSGetId */
                    static const char MIE_ID[56] = "315-6149    COPYRIGHT SEGA ENTERPRISES CO,LTD.  1998";
                    resp[0] = 0x83 | (src_addr << 8) | (dst_addr << 16) | (0x07 << 24);
                    memcpy(&resp[1], MIE_ID, 28);
                    resp[8] = 0x83 | (src_addr << 8) | (dst_addr << 16) | (0x05 << 24);
                    memcpy(&resp[9], MIE_ID + 28, 20);
                    break;
                }

                case 0x84: /* MDC_JVSSelfTest */
                    resp[0] = 0x85 | (src_addr << 8) | (dst_addr << 16) | (0x01 << 24);
                    resp[1] = 0;
                    break;

                case 0x86: { /* MDC_JVSCommand */
                    uint8_t subcmd = in_bytes[4];
                    if (maple_log < 20) {
                        maple_log++;
                        printf("[JVS] subcmd=0x%02X\n", subcmd);
                    }
                    /* Generic OK response for all JVS subcommands */
                    resp[0] = 0x87 | (src_addr << 8) | (dst_addr << 16) | (0x01 << 24);
                    resp[1] = 0;
                    if (subcmd == 0x15) {
                        /* Read controls: return 14 words */
                        resp[0] = 0x87 | (src_addr << 8) | (dst_addr << 16) | (0x0E << 24);
                        resp[1] = 0x00000001;
                        for (int i = 2; i <= 14; i++) resp[i] = 0;
                    }
                    break;
                }

                default:
                    resp[0] = (uint32_t)-1;
                    break;
                }
            }
        }
        /* else: NOP, Reset, SDCKB - just skip */

        /* Advance to next descriptor */
        addr += 8 + plen * 4;
    }
}

MapleController* dc_maple_get_controller(DCHardware *hw, int port) {
    if (port < 0 || port >= 4) return NULL;
    if (!hw->controller_connected[port]) return NULL;
    return &hw->controllers[port];
}

/* ========== AICA Sound ========== */

void dc_aica_init(DCHardware *hw) {
    printf("[AICA] Sound processor initialized\n");
    hw->aica_arm_running = false;
}

void dc_aica_write_channel(DCHardware *hw, int ch, uint32_t offset, uint32_t val) {
    (void)hw;
    (void)ch;
    (void)offset;
    (void)val;
    /* TODO: Implement AICA channel control */
}

/* Timer A is the driver's heartbeat. The counter runs off the 44.1kHz sample
 * clock through a prescaler, and wraps past 0xFF into an interrupt.
 *
 * ponytail: driven off the wall clock rather than a cycle count, because
 * nothing here counts SH-4 cycles to pace it against. That makes the tick rate
 * right on average and jittery instant to instant, which a sound driver
 * tolerates - it is counting interrupts, not timing them. ARM7_IPS below is the
 * knob if the driver turns out to care.
 */
/* The real part runs at 2.8MHz. Pace it off the wall clock rather than off
 * how often the SH-4 happens to poll: tying it to the poll rate made the sound
 * processor's speed a function of what the game was doing, and during sound
 * init - which is exactly when the driver has work to do - the SH-4 polls
 * rarely enough to starve it to about 97k instructions a second. The driver
 * then took over a second to answer a request the game expected in
 * microseconds, and the tone bank load gave up before it landed. */
#define ARM7_HZ   2800000
/* Big on purpose. The processor only advances when the SH-4 reaches
 * dc_aica_update, which happens once per 256 SH-4 memory accesses - so the
 * busier the SH-4, the more the sound chip runs, which is exactly backwards.
 * When the game is *waiting* on the driver it does almost no memory access,
 * the driver is called sixty times a second instead of thousands, and the wait
 * can never end: the thing being waited for only runs when the waiter is busy.
 *
 * A burst large enough to clear a whole tick's debt in one call ought to break
 * that loop. Tried at 50000 and it did not - the processor is not
 * debt-limited, so the shortfall is upstream of this. Left at a size that
 * cannot stall the SH-4 noticeably. */
#define ARM7_MAX_BURST 4000
/* One tick of the coarsest clock we run on. GetTickCount64 moves in 15.6ms
 * steps, so a debt ceiling below 15.6ms x 2.8MHz = ~44k instructions throws
 * away most of every tick and the processor crawls at a twentieth of its
 * speed - which starved ChuChu Rocket's driver of the Timer A interrupts its
 * initialisation counts on. */
#define ARM7_MAX_DEBT  64000    /* was 20000. Bigger is worse past this: the
                                 * processor only advances inside an SH-4
                                 * memory access, so a large catch-up burst
                                 * stalls the SH-4, which delays the next
                                 * poll, which grows the debt again. Letting
                                 * it reach 600k cost the SH-4 six sevenths
                                 * of its memory traffic and the game stopped
                                 * rendering entirely. */

void dc_aica_update(DCHardware *hw) {
    (void)hw;
    if (!g_arm7.running)
        return;

    aica_advance_timer_a();

    uint64_t now = platform_get_ticks_ms();

    /* Instructions owed for the time that has actually passed, kept as a debt
     * rather than a per-call quota.
     *
     * The processor only advances when the SH-4 gets here, so anything that
     * stalls the SH-4 - a printf in a trace build, a slow frame - is time the
     * sound processor loses. Capping each burst and throwing the rest away
     * made that permanent: with tracing on, the driver fell far enough behind
     * that the game's tone bank load overtook it and failed, so turning on the
     * instrumentation was enough to break the thing being instrumented.
     * Carrying the debt lets it catch up on the next poll instead. */
    static uint64_t arm_last_ms;
    static int64_t  arm_debt;
    if (!arm_last_ms) arm_last_ms = now;
    {
        /* DCRECOMP_ARM7_HZ / _BURST / _DEBT override these, for working out
         * whether a game is racing the sound processor. */
        static int hz = -1, maxburst, maxdebt;
        if (hz < 0) { const char *e;
                      e = getenv("DCRECOMP_ARM7_HZ");    hz = e ? atoi(e) : ARM7_HZ;
                      e = getenv("DCRECOMP_ARM7_BURST"); maxburst = e ? atoi(e) : ARM7_MAX_BURST;
                      e = getenv("DCRECOMP_ARM7_DEBT");  maxdebt = e ? atoi(e) : ARM7_MAX_DEBT;
                      if (hz < 1) hz = ARM7_HZ;
                      if (maxburst < 1) maxburst = ARM7_MAX_BURST;
                      if (maxdebt < 1) maxdebt = ARM7_MAX_DEBT; }
        arm_debt += (int64_t)(now - arm_last_ms) * (hz / 1000);
        arm_last_ms = now;
        if (arm_debt > maxdebt) arm_debt = maxdebt;
        int burst = arm_debt > maxburst ? maxburst : (int)arm_debt;
        if (burst > 0) {
            g_in_arm7 = 1;
            arm7_run(&g_arm7, burst);
            g_in_arm7 = 0;
            arm_debt -= burst;
        }
    }

    /* DCRECOMP_ARM7=1: is the driver running code, and is it going anywhere? */
    static int report = -1;
    if (report < 0) report = getenv("DCRECOMP_ARM7") ? 1 : 0;
    if (report) {
        static uint64_t next_ms;
        static uint64_t last_instrs;
        if (now >= next_ms) {
            next_ms = now + 1000;
            printf("[ARM7] pc=%08X cpsr=%08X mode=%02X  +%llu instrs  "
                   "scipd=%04X scieb=%04X mcipd=%04X\n",
                   g_arm7.r[15], g_arm7.cpsr, g_arm7.cpsr & 0x1F,
                   (unsigned long long)(g_arm7.instructions - last_instrs),
                   *aica_reg(AICA_SCIPD), *aica_reg(AICA_SCIEB),
                   *aica_reg(AICA_MCIPD));
            last_instrs = g_arm7.instructions;
            arm7_dump_polled_regs();
            arm7_dump_polled_ram();
            printf("[ARM7] timerA fires=%u  ta=%04X  fiq_taken=%llu\n",
                   g_timer_a_fires, *aica_reg(AICA_TIMER_A),
                   (unsigned long long)arm7_fiq_count(&g_arm7));
            { const uint8_t *ram = sh4_get_aica_ram_ptr();
              if (ram) {
                  printf("[ARM7] mailbox 12200:");
                  for (int i = 0; i < 8; i++)
                      printf(" %08X", ((const uint32_t *)(ram + 0x12200))[i]);
                  printf("\n[ARM7] reply 12400: %08X   EXEC 000F8: %08X\n",
                         *(const uint32_t *)(ram + 0x12400),
                         *(const uint32_t *)(ram + 0xF8));
              } }
        }
    }
}

/* ========== GD-ROM ========== */

/* The drive signals completion with an external interrupt: SB_ISTEXT bit 0,
 * summarised into SB_ISTNRM bit 30. A game's interrupt dispatcher is what then
 * runs the driver's completion callback, so a command that finishes without
 * this is a command the driver never learns about. */
void dc_gdrom_signal_complete(DCHardware *hw) {
    if (!hw) return;
    hw->sb_istext |= 1u;          /* external: GD-ROM */
    hw->sb_istnrm |= (1u << 30);  /* summary bit for external interrupts */
    hw->sb_istnrm |= (1u << 14);  /* G1 DMA end - how a DMAREAD finishes */
}

/* What the BIOS's GD-ROM interrupt service does on hardware: reading the
 * drive's status register drops its interrupt line. With the BIOS emulated at
 * the syscall level nothing reads that register, so the line stayed up and the
 * game's handler ran tens of thousands of times a second. */
void dc_gdrom_ack(DCHardware *hw) {
    if (!hw) return;
    hw->sb_istext &= ~1u;
    hw->sb_istnrm &= ~(1u << 14);
    if (!hw->sb_istext) hw->sb_istnrm &= ~(1u << 30);
}

/* The AICA signals the SH-4 the same way the drive does: an external
 * interrupt, SB_ISTEXT bit 1, summarised into SB_ISTNRM bit 30. */
void dc_hw_signal_aica(DCHardware *hw) {
    if (!hw) return;
    hw->sb_istext |= (1u << 1);
    hw->sb_istnrm |= (1u << 30);
}

void dc_gdrom_init(DCHardware *hw) {
    printf("[GDROM] Drive initialized\n");
    hw->gdrom_status = 0;
}

int dc_gdrom_read_sectors(DCHardware *hw, uint32_t lba, uint32_t count, void *buf) {
    (void)hw;
    (void)lba;
    (void)count;
    (void)buf;
    /* TODO: Read from extracted disc files */
    return 0;
}

/* For the heartbeat: how much work the sound processor has done. */
uint64_t dc_aica_arm_instructions(void) { return arm7_instruction_count(&g_arm7); }

/* One-shot: what is the sound processor doing right now? */
void dc_aica_arm_state(void) {
    printf("[AICA] driver pc=%08X mode=%02X scipd=%04X scieb=%04X intreq=%u\n",
           g_arm7.r[15], g_arm7.cpsr & 0x1F,
           g_aica_regs[AICA_SCIPD / 4], g_aica_regs[AICA_SCIEB / 4],
           aica_int_level());
    arm7_dump_polled_regs();
}
