#ifndef AICA_MIX_H
#define AICA_MIX_H
#include <stdint.h>
/* `regs` is the AICA register file as 32-bit words (0x00700000-0x00707FFF). */
void aica_mix_keyonex(const uint32_t *regs);
void aica_mix_generate(const uint32_t *regs, int frames);
uint32_t aica_mix_monitor_read(const uint32_t *regs, uint32_t off);
void aica_mix_dump(const uint32_t *regs);
#endif
