/*
 * Copyright (c) 2026 Jabil Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief TI ADS79xx ADC extended API (GPIO helpers for child GPIO controller drivers)
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_ADC_ADS79XX_H_
#define ZEPHYR_INCLUDE_DRIVERS_ADC_ADS79XX_H_

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>

int ads79xx_gpio_set_output(const struct device *dev, uint8_t pin, bool initial_value);

int ads79xx_gpio_set_input(const struct device *dev, uint8_t pin);

int ads79xx_gpio_deconfigure(const struct device *dev, uint8_t pin);

int ads79xx_gpio_set_pin_value(const struct device *dev, uint8_t pin, bool value);

int ads79xx_gpio_get_pin_value(const struct device *dev, uint8_t pin, bool *value);

int ads79xx_gpio_port_get_raw(const struct device *dev, gpio_port_value_t *value);

int ads79xx_gpio_port_set_masked_raw(const struct device *dev, gpio_port_pins_t mask,
				     gpio_port_value_t value);

int ads79xx_gpio_port_toggle_bits(const struct device *dev, gpio_port_pins_t pins);

#endif /* ZEPHYR_INCLUDE_DRIVERS_ADC_ADS79XX_H_ */
