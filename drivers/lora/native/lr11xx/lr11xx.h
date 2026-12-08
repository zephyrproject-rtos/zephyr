/*
 * Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_LORA_LR11XX_LR11XX_INTERNAL_H_
#define ZEPHYR_DRIVERS_LORA_LR11XX_LR11XX_INTERNAL_H_

#include <zephyr/kernel.h>
#include <zephyr/drivers/lora.h>

#include "lora_radio.h"
#include "lr11xx_hal.h"
#include "lr11xx_regs.h"

/* Matches GetVersion 'Use Case' */
enum lr11xx_variants {
	LR11XX_INVALID = 0,
	LR11XX_LR1110 = 0x1,
	LR11XX_LR1120 = 0x2,
	LR11XX_LR1121 = 0x3,
	LR11XX_VARIANT_BOOTLOADER = 0xdf,
};

/* Matches DTS enum */
enum lr11xx_tcxo_voltages {
	LR11XX_TCXO_1600 = 0,
	LR11XX_TCXO_1700 = 1,
	LR11XX_TCXO_1800 = 2,
	LR11XX_TCXO_2200 = 3,
	LR11XX_TCXO_2400 = 4,
	LR11XX_TCXO_2700 = 5,
	LR11XX_TCXO_3000 = 6,
	LR11XX_TCXO_3300 = 7,
	LR11XX_NO_TCXO = 8,
};

enum lr11xx_lf_clock {
	LR11XX_LF_CLOCK_RC = 0,
	LR11XX_LF_CLOCK_CRYSTAL = 1,
	LR11XX_LF_CLOCK_SIGNAL = 2,
	LR11XX_LF_CLOCK_MAX = 3,
};

struct lr11xx_rfsw_config {
	uint8_t enable;
	uint8_t standby;
	uint8_t rx;
	uint8_t tx;
	uint8_t tx_hp;
	uint8_t tx_hf;
	uint8_t gnss;
	uint8_t wifi;
};

struct lr11xx_config {
	/* Must be first */
	struct lora_radio_config common;
	/* Must be second */
	struct lr11xx_hal_config hal;
	enum lr11xx_variants variant;
	enum lr11xx_lf_clock lf_clk;
	enum lr11xx_tcxo_voltages tcxo_voltage;
	uint16_t tcxo_startup_delay_ms;
	struct lr11xx_rfsw_config rfsw;
	bool use_dcdc;
	bool force_ldro;
	bool rx_boosted;
};

struct lr11xx_data {
	/* Must be first */
	struct lora_radio_data common;
	/* Must be second */
	struct lr11xx_hal_data hal;

	struct lora_modem_config config;
};

#endif /* ZEPHYR_DRIVERS_LORA_LR11XX_LR11XX_INTERNAL_H_ */
