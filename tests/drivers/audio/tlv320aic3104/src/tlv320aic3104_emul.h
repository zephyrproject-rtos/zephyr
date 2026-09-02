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

void tlv320aic3104_emul_fail_read_at(const struct emul *target, uint8_t page, uint8_t addr);

void tlv320aic3104_emul_reset(const struct emul *target);
