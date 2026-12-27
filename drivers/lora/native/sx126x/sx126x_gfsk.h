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

#endif /* ZEPHYR_DRIVERS_LORA_NATIVE_SX126X_GFSK_H_ */
