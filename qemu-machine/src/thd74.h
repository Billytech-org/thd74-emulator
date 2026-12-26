/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Kenwood TH-D74 (TI OMAP-L138, ARM926EJ-S) research machine for QEMU.
 * Addresses: TI SPRUH77C (OMAP-L138 TRM) and the TH-D74E service manual.
 */
#ifndef HW_ARM_THD74_H
#define HW_ARM_THD74_H

#include "qemu/osdep.h"
#include "qemu/log.h"

/*
 * Guest PC of the current device access, for logs (under TCG it is TB-granular and may
 * point a few instructions back; the lite build gives the exact PC).
 */
#ifdef THD7X_LITE
uint32_t thd7x_lite_pc(void);
#define thd7x_pc() thd7x_lite_pc()
#else
#include "hw/core/cpu.h"
static inline uint32_t thd7x_pc(void)
{
    return current_cpu ? (uint32_t)current_cpu->cc->get_pc(current_cpu) : 0;
}
#endif

/* Memory map */
#define THD74_DDR_BASE        0xC0000000u   /* 64 MiB mobile DDR (IC701) */
#define THD74_DDR_SIZE        (64u << 20)
#define THD74_NOR_BASE        0x60000000u   /* EMIFA CS2: 32 MiB NOR (IC705) */
#define THD74_NOR_SIZE        (32u << 20)
#define THD74_NOR_SECTOR      (128u << 10)
#define THD74_LCD_CMD         0x64000000u   /* EMIFA CS4, LCD command port */
#define THD74_LCD_DATA        0x65000000u   /* LCD data port */
#define THD74_SHRAM_BASE      0x80000000u   /* 128 KiB shared RAM */
#define THD74_ARMRAM_BASE     0xFFFF0000u   /* 8 KiB ARM local RAM (high vectors) */
#define THD74_DSPL2_BASE      0x11800000u   /* DSP L2 RAM, 256 KiB */
#define THD74_AINTC_BASE      0xFFFEE000u

/* App image: flash 0x200000 copied to DDR, header load record size 0x500000 */
#define THD74_APP_FLASH_OFF   0x200000u
#define THD74_APP_COPY_SIZE   0x500000u

/* AINTC system interrupt numbers (SPRUH77C Table 12-1) */
#define IRQ_EDMA0_CC0_INT0 11
#define IRQ_EDMA0_CC0_ERR  12
#define IRQ_I2C0     15
#define IRQ_RTC      19
#define IRQ_SPI0     20
#define IRQ_T64P0_12 21
#define IRQ_T64P0_34 22
#define IRQ_T64P1_12 23
#define IRQ_T64P1_34 24
#define IRQ_UART0    25
#define IRQ_CHIPINT0 28           /* SYSCFG_CHIPINT0-3: 28-31 */
#define IRQ_GPIO_B0  42
#define IRQ_I2C1     51
#define IRQ_UART1    53
#define IRQ_SPI1     56
#define IRQ_USB0     58
#define IRQ_UART2    61
#define IRQ_T64P2    68
#define IRQ_MMCSD1   72
#define IRQ_EDMA1_CC0_INT0 93
#define IRQ_EDMA1_CC0_ERR  94
#define IRQ_T64P3    96
#define AINTC_NUM_IRQ 101

/* GPIO model input line for GPn[m] (bank n, bit m; named gpio "pin") */
#define GPIO_PIN(bank, bit) ((bank) * 16 + (bit))

#define TYPE_OMAPL138_AINTC "omapl138-aintc"
#define TYPE_OMAPL138_TIMER "omapl138-timer64p"
#define TYPE_OMAPL138_I2C   "omapl138-i2c"
#define TYPE_OMAPL138_GPIO  "omapl138-gpio"
#define TYPE_OMAPL138_EDMA  "omapl138-edma3cc"
#define TYPE_OMAPL138_SPI   "omapl138-spi"
#define TYPE_OMAPL138_UART  "omapl138-uart"
#define TYPE_OMAPL138_RTC   "omapl138-rtc"
#define TYPE_OMAPL138_USB   "omapl138-usb"
#define TYPE_OMAPL138_MMCSD "omapl138-mmcsd"
#define TYPE_THD74_REGS     "thd74-regs"
#define TYPE_THD74_LCD      "thd74-lcd"
#define TYPE_THD74_I2C_DEV  "thd74-i2c-dev"
#define TYPE_THD74_DSP      "thd74-dsp"
#define TYPE_THD74_IC730    "thd74-ic730"
#define TYPE_CHARDEV_THD74_SUBMPU "chardev-thd74-submpu"

/* DSP stand-in (thd74_dsp.c): PSC0 MDCTL15.LRST changes */
void thd74_dsp_set_reset(DeviceState *dsp, bool released);

/* Register-file personalities (thd74-regs "kind" property) */
enum {
    REGS_PLAIN = 0,
    REGS_PLLC0,
    REGS_PLLC1,
    REGS_PSC,
    REGS_SYSCFG0,
};

/*
 * Debug trace: THD74_DEBUG=all or a comma list of categories
 * (aintc,timer,i2c,i2creg,lcd,regs,gpio,speaker,edma,edmareg,spi,spireg,uart,dsp,submpu,
 * keys,rtc).
 * Add "time" to prefix each line with the guest (virtual) clock in seconds.
 */
/*
 * Speaker gate (AFBS high and SPMI low, see gpio_speaker in thd74.c): 1 while the
 * radio's AF amplifier is on and unmuted. Written by the GPIO model, read by the
 * DSP thread (audio-out-gate), with qatomic.
 */
extern int thd74_speaker_on;

bool thd74_debug_on(const char *cat);
const char *thd74_debug_time(void);
#define thd74_debug(cat, fmt, ...) do { \
        if (thd74_debug_on(cat)) { \
            fprintf(stderr, "%s[%s] " fmt "\n", thd74_debug_time(), cat, ## __VA_ARGS__); \
        } \
    } while (0)

#endif
