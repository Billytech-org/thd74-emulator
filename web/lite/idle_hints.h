/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Idle hints: firmware whose idle task polls instead of waiting for an interrupt. Taking the
 * branch at `branch` to `target` then sleeps like WFI until the next timer or interrupt. A hint
 * is armed only if the halfwords at both addresses match, so other firmware runs unhinted.
 */
#ifndef THD7X_IDLE_HINTS_H
#define THD7X_IDLE_HINTS_H
#include <stdint.h>
static const struct { const char *what; uint32_t branch, target; uint16_t branch_insn, target_insn; uint32_t branch2; uint16_t branch2_insn; uint32_t branch3; uint16_t branch3_insn; } idle_hints[] = {
    { "TH-D74 V1.11 idle task", 0xC00A8358, 0xC00A8312, 0xE7DB, 0x7820 },   /* b.n back to the loop top */
    /* three ways back to the poll call at 0xC00BEA4C: b.n after the [r4] = 1 / state 1 work, and the two bne
       for [r4] clear and for [r4] set with state (0xC002AAB0) not 7 */
    { "TH-D75 V1.03 idle task", 0xC00BEA92, 0xC00BEA4C, 0xE7DB, 0xF793, 0xC00BEA30, 0xD10C, 0xC00BEA38, 0xD108 },
};
#endif
