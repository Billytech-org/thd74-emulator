/*
 * OMAP-L138 DSP subsystem around the C674x core: the parts the TH-D74's DSP
 * program drives directly (SPRUH77C, SPRUFK5A):
 *
 *   0x01800000  megamodule interrupt controller (event flags, combiner, INTMUX)
 *   0x01840000  cache control (accepted; block operations complete at once)
 *   0x01C00000  EDMA3_0 channel controller 0 (PaRAM, events, shadow region 1
 *               completion interrupt = DSP event 8)
 *   0x01D00000  McASP0 registers, 0x01D02000 its DMA data port; slot timing
 *               from its clock registers, DMA events to EDMA channels 0/1
 *
 * Everything else (SYSCFG CHIPSIG, GPIO, PSC, ...) goes to the ext_read and
 * ext_write hooks, so the host (QEMU, or emu/c6x/dsprun) can share those
 * devices with the ARM. Host devices raise DSP events with c6x_dsp_event().
 *
 * No QEMU dependency: plain C, used by qemu-machine and by emu/c6x.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef C6X_DSP_H
#define C6X_DSP_H

#include <stdio.h>
#include "c674x.h"

#define C6X_DSP_EVT_EDMA_CC0_INT1   8
#define C6X_DSP_EVT_CHIPINT2        5
#define C6X_DSP_EVT_CHIPINT3        67
#define C6X_DSP_EVT_MCASP0          61

typedef struct C6xDspHooks {
    void *opaque;
    /* addresses outside the subsystem's own devices */
    uint32_t (*ext_read)(void *opaque, uint32_t addr, int size);
    void (*ext_write)(void *opaque, uint32_t addr, uint32_t val, int size);
    /* McASP0 serializer data: slot within the frame, serializer number */
    uint32_t (*audio_in)(void *opaque, int slot, int ser);
    void (*audio_out)(void *opaque, int slot, int ser, uint32_t val);
    /* one line of diagnostics (unknown registers, first use of a device) */
    void (*log)(void *opaque, const char *msg);
} C6xDspHooks;

typedef struct C6xDsp {
    C674x cpu;
    C6xDspHooks h;
    double cpu_hz;

    struct {
        uint32_t flag[4], mask[4], expmask[4];
        uint32_t intmux[3], aegmux[2], intdmask;
        uint8_t level;          /* combined event outputs 0-3 */
        uint32_t regs[0x80];    /* everything else, read back as written */
    } intc;

    uint32_t cache[0x40];       /* 0x01840000-0x018400FC */
    uint32_t mar[256];          /* 0x01848000-0x018483FC */

    struct {
        uint32_t er, eer, cer, emr, ipr, ier, qer, qeer;
        uint32_t drae[4];
        uint32_t glob[0x400];   /* 0x0000-0x0FFF, read back as written */
        uint8_t param[128 * 32];
        bool int1;              /* shadow region 1 interrupt line */
        uint64_t transfers, words;
    } edma;

    struct {
        uint32_t r[0x300 / 4];
        uint32_t gbl;
        bool rx_on, tx_on;
        double slot_cycles, next_slot;
        int slot, nslots;
        int rx_ser[16], nrx, rx_i;
        int tx_ser[16], ntx, tx_i;
        int tx_slot;                    /* slot the words being written will play in */
        uint64_t frames, rx_events, tx_events;
    } mcasp;

    uint32_t logged[64];        /* addresses already reported as unknown */
    int nlogged;

    /* PC profile: busy cycles by 32-byte block, sampled every prof_step cycles */
    struct {
        uint32_t step;          /* 0 = off */
        uint64_t next, samples;
        uint32_t *l2, *sh, *ddr;
    } prof;
} C6xDsp;

/* ram: up to 8 {base, size, host} ranges (L2, shared RAM, DDR, ...) */
void c6x_dsp_init(C6xDsp *d, const C6xDspHooks *h, double cpu_hz,
                  const uint32_t (*ram)[2], uint8_t *const *host, int nram);
void c6x_dsp_reset(C6xDsp *d, uint32_t entry);
/*
 * An overlay: load the allocated sections (PROGBITS, NOBITS as zeros) of a little-endian ELF32 image over DSP RAM
 * (after the program is in place, before c6x_dsp_reset, which drops decoded code). Sections, not PT_LOAD segments:
 * a segment can span a gap the linker filled. Every section must lie in one RAM range; nothing is written
 * otherwise. Returns the number of sections (their [start, end) in seg[0..max-1] when seg is not NULL), or -1 with
 * *err set. A module patched in this way is not part of this program; it is read from a file at run time.
 */
int c6x_dsp_overlay(C6xDsp *d, const uint8_t *elf, size_t len, uint32_t (*seg)[2], int max, const char **err);
/* run for `cycles` CPU cycles (peripheral time advances with the CPU) */
void c6x_dsp_run(C6xDsp *d, uint64_t cycles);
/* an event from a host device (e.g. CHIPSIG3 -> 67) */
void c6x_dsp_event(C6xDsp *d, int evt);
void c6x_dsp_free(C6xDsp *d);
/* L1 cache-miss counting (cpu.cache), regions from the MAR registers */
void c6x_dsp_cache_sim(C6xDsp *d, bool on);
/*
 * Stall estimate from the miss counts, with these assumed penalties (CPU
 * cycles per miss; not measured on the radio): L1P line from L2 SRAM, L1D
 * line from L2 SRAM, a line or uncached access from external memory (DDR),
 * an uncached access to the on-chip shared RAM.
 */
#define C6X_PEN_L1P_L2   6
#define C6X_PEN_L1D_L2   10
#define C6X_PEN_EXT      80
#define C6X_PEN_SHRAM    20
uint64_t c6x_dsp_stall_estimate(C6xDsp *d, const C6xCacheSim *since, char *buf, int len);
/* PC profile: sample every `step` busy cycles (0 = off); start clears it */
void c6x_dsp_profile(C6xDsp *d, uint32_t step);
/* write "ADDR CYCLES PERCENT" lines, busiest first; returns lines written */
int c6x_dsp_profile_write(C6xDsp *d, FILE *f);

#endif
