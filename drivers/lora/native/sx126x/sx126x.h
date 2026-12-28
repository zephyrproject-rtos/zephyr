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

/* Longest transmission the radio may make, unless it goes on for as long as there is data */
#define SX126X_TX_TIMEOUT_MS 10000U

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
	SX126X_SETTING_IRQ_MASK,
	SX126X_SETTING_COUNT,
};

/* The longest one, the GFSK packet parameters */
#define SX126X_SETTING_LEN_MAX 9U

struct sx126x_setting_value {
	/* 0 when what the chip holds is not known */
	uint8_t len;
	uint8_t val[SX126X_SETTING_LEN_MAX];
};

/* What the driver keeps of a packet that is on air, see sx126x_gfsk.c */
enum sx126x_gfsk_state {
	SX126X_GFSK_IDLE = 0,
	SX126X_GFSK_TX,
	/* Listening for a sync word */
	SX126X_GFSK_RX_SEARCH,
	/* Waiting for the bytes that tell the length */
	SX126X_GFSK_RX_HEADER,
	SX126X_GFSK_RX_BODY,
};

/* No value of the register */
#define SX126X_GFSK_MATCH_UNKNOWN (-1)

/* Bytes moved at once between the radio and a streaming callback */
#define SX126X_GFSK_CHUNK 64U

struct sx126x_gfsk_xfer {
	/* Stands in for the buffer level interrupt the radio does not have */
	struct k_timer timer;
	enum sx126x_gfsk_state state;
	/* Bytes of the packet: receiving, all of them; sending, the ones loaded so far */
	uint32_t total;
	/* Bytes read from the radio, or sent by it */
	uint32_t done;
	/* Ring address behind the last of the done bytes */
	uint8_t last_ptr;
	/* Payload length register, SX126X_GFSK_MATCH_UNKNOWN when not known */
	int16_t match;
	int16_t rssi;
	/* The fill callback may have more bytes for the packet */
	bool fill;
	/* The infinite sequence bit is set, or may be */
	bool infinite;
	uint8_t chunk[SX126X_GFSK_CHUNK];
};

struct sx126x_data {
	/* Must be first */
	struct lora_radio_data common;

	struct sx126x_hal_data hal;

	/* Woken since it was last put to sleep */
	bool awake;
	/* Woken by a configuration, before which the image calibration may have aged */
	bool cal_due;
	/*
	 * It has lost what it does not retain in sleep mode: until a wake-up is complete, and
	 * after a duty cycle, in which it sleeps by itself
	 */
	bool slept;
	enum sx126x_chip_mode chip_mode;
	/* When the reception started, and whether the RSSI has had the time to settle since */
	uint32_t rx_start_cyc;
	bool rssi_settled;
	struct sx126x_setting_value settings[SX126X_SETTING_COUNT];

	/* Current configuration */
	struct lora_modem_config config;
	/* Set when the GFSK configuration, rather than the LoRa one,
	 * describes the radio
	 */
	struct lora_modem_config_gfsk gfsk_config;
	bool gfsk;
#ifdef CONFIG_LORA_GFSK
	struct sx126x_gfsk_xfer xfer;
#endif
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

/* Go to a standby mode, unless the chip is in it already */
int sx126x_ensure_standby(const struct device *dev, uint8_t mode);
int sx126x_set_tx(const struct device *dev, uint32_t timeout_ms);
int sx126x_set_rx(const struct device *dev, uint32_t timeout_ms);
int sx126x_clear_irq_status(const struct device *dev, uint16_t mask);
int sx126x_get_rssi_inst(const struct device *dev, int16_t *rssi);
void sx126x_set_rf_path(const struct device *dev, bool enable, bool tx);
/* Work-around the radio needs before each transmission */
int sx126x_apply_tx_modulation_workaround(const struct device *dev, bool lora_bw_500);

#endif /* ZEPHYR_DRIVERS_LORA_SX126X_SX126X_INTERNAL_H_ */
