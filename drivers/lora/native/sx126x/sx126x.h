/*
 * Copyright (c) 2026 Carlo Caione <ccaione@baylibre.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_LORA_SX126X_SX126X_INTERNAL_H_
#define ZEPHYR_DRIVERS_LORA_SX126X_SX126X_INTERNAL_H_

#include <zephyr/kernel.h>
#include <zephyr/drivers/lora.h>

#include "lora_radio.h"
#include "sx126x_hal.h"
#include "sx126x_regs.h"

/* Standby mode the chip is known to be in */
enum sx126x_chip_mode {
	/* Receiving, sending, asleep, or not known */
	SX126X_CHIP_OTHER = 0,
	SX126X_CHIP_STANDBY_RC,
	/* The crystal or TCXO running */
	SX126X_CHIP_STANDBY_XOSC,
};

/* Settings the chip keeps, asleep too, and that are only written when they change */
enum sx126x_setting {
	SX126X_SETTING_PACKET_TYPE,
	SX126X_SETTING_IMAGE_CAL,
	SX126X_SETTING_FREQUENCY,
	SX126X_SETTING_POWER,
	SX126X_SETTING_MODULATION,
	SX126X_SETTING_PACKET,
	SX126X_SETTING_SYNC_WORD,
	SX126X_SETTING_RX_GAIN,
	SX126X_SETTING_COUNT,
};

/* The longest one, the GFSK packet parameters */
#define SX126X_SETTING_LEN_MAX 9U

struct sx126x_setting_value {
	/* 0 when what the chip holds is not known */
	uint8_t len;
	uint8_t val[SX126X_SETTING_LEN_MAX];
};

struct sx126x_data {
	/* Must be first */
	struct lora_radio_data common;

	struct sx126x_hal_data hal;

	/* Woken since it was last put to sleep */
	bool awake;
	/*
	 * It has lost what it does not retain in sleep mode: until a wake-up is complete, and
	 * after a duty cycle, in which it sleeps by itself
	 */
	bool slept;
	enum sx126x_chip_mode chip_mode;
	struct sx126x_setting_value settings[SX126X_SETTING_COUNT];

	/* Current configuration */
	struct lora_modem_config config;
	/* Set when the GFSK configuration, rather than the LoRa one,
	 * describes the radio
	 */
	struct lora_modem_config_gfsk gfsk_config;
	bool gfsk;
};

/*
 * Whether the chip holds this value of a setting. If not, the setting is marked as not known: the
 * caller writes it, and tells with sx126x_setting_written() when that has worked.
 */
bool sx126x_setting_is(struct sx126x_data *data, enum sx126x_setting setting, const void *val,
		       size_t len);
void sx126x_setting_written(struct sx126x_data *data, enum sx126x_setting setting, const void *val,
			    size_t len);
/* Send a command that sets a setting, unless the chip holds the value already */
int sx126x_write_setting(const struct device *dev, enum sx126x_setting setting, uint8_t opcode,
			 const uint8_t *buf, size_t len);
/* Have everything written again */
void sx126x_forget_settings(struct sx126x_data *data);

int sx126x_set_packet_type(const struct device *dev, uint8_t type);
int sx126x_set_rx_gain(const struct device *dev, bool boosted);
int sx126x_config_carrier(const struct device *dev, uint32_t frequency, int8_t tx_power);

#endif /* ZEPHYR_DRIVERS_LORA_SX126X_SX126X_INTERNAL_H_ */
