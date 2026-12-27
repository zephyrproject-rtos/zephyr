/*
 * Copyright (c) 2026 RAKwireless Technology Limited
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_LORA_NATIVE_SX126X_GFSK_H_
#define ZEPHYR_DRIVERS_LORA_NATIVE_SX126X_GFSK_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/lora.h>

/**
 * @brief Set the radio up for GFSK
 *
 * @param dev    LoRa device
 * @param config Configuration to apply
 * @return 0 on success, negative on error
 */
int sx126x_lora_config_gfsk(const struct device *dev, const struct lora_modem_config_gfsk *config);

/**
 * @brief Write the GFSK packet parameters the configuration asks for
 *
 * @param dev         LoRa device
 * @param gfsk        Configuration the radio is running
 * @param payload_len Length of the packet, unless the configuration fixes it. For a reception,
 *                    the longest one to accept.
 * @param rx          For a reception
 * @return 0 on success, negative on error
 */
int sx126x_set_gfsk_packet_params(const struct device *dev,
				  const struct lora_modem_config_gfsk *gfsk, uint8_t payload_len,
				  bool rx);

/** @brief Set up the state of the packets, once at boot */
void sx126x_gfsk_init(const struct device *dev);

/**
 * @brief Forget the packet on air. Does not talk to the radio.
 *
 * To be called before the radio is taken out of an operation.
 */
void sx126x_gfsk_stop(const struct device *dev);

/** @brief Undo what a packet set in the radio for itself, the radio being in standby */
int sx126x_gfsk_clean_up(const struct device *dev);

/** @brief The radio has lost the registers its sleep mode does not retain */
void sx126x_gfsk_sleep(const struct device *dev);

/*
 * The operations with a packet length callback, for which the driver finds where the packets end.
 * They have the meaning of their counterparts in struct lora_radio_ops.
 */
int sx126x_gfsk_tx_start(const struct device *dev, const uint8_t *buf, uint32_t len);
int sx126x_gfsk_rx_start(const struct device *dev);
int sx126x_gfsk_rx_read(const struct device *dev, uint8_t *buf, uint8_t size, int16_t *rssi,
			int8_t *snr);

/** @brief Wait until the reception has gone on for long enough to have a valid RSSI */
void sx126x_gfsk_wait_rssi(const struct device *dev);

/**
 * @brief Move the packet on air forward
 *
 * @param dev LoRa device
 * @param irq Interrupts the radio raised, 0 included. Takes those to report for the packet.
 * @return 0 on success, negative when the packet failed
 */
int sx126x_gfsk_service(const struct device *dev, uint32_t *irq);

#endif /* ZEPHYR_DRIVERS_LORA_NATIVE_SX126X_GFSK_H_ */
