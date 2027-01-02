/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdint.h>

#include <zephyr/drivers/emul.h>

uint8_t tlv320aic3104_emul_last_val(const struct emul *target, uint8_t page, uint8_t addr);

void tlv320aic3104_emul_set_val(const struct emul *target, uint8_t page, uint8_t addr, uint8_t val);

void tlv320aic3104_emul_fail_write_at(const struct emul *target, uint8_t page, uint8_t addr);

/* Fail only the next write to the register */
void tlv320aic3104_emul_fail_next_write_at(const struct emul *target, uint8_t page, uint8_t addr);

void tlv320aic3104_emul_fail_read_at(const struct emul *target, uint8_t page, uint8_t addr);

/* Keep the R96 flags on a read, until the next reset */
void tlv320aic3104_emul_set_r96_latched(const struct emul *target);

/*
 * Position of the last write to a page 0 register among all page 0 writes since the last
 * emulator reset, counted from 1. 0 when the register was not written.
 */
unsigned int tlv320aic3104_emul_write_seq(const struct emul *target, uint8_t reg);

/* Writes since the last emulator reset to registers that are reserved on the TLV320AIC3104 */
unsigned int tlv320aic3104_emul_reserved_writes(const struct emul *target);

void tlv320aic3104_emul_reset(const struct emul *target);
