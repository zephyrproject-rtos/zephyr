/*
 * Copyright (c) 2020 Friedt Professional Engineering Services, Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Backend API for emulated GPIO
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_GPIO_GPIO_EMUL_H_
#define ZEPHYR_INCLUDE_DRIVERS_GPIO_GPIO_EMUL_H_

#include <zephyr/types.h>
#include <zephyr/drivers/gpio.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Emulated GPIO backend API
 * @defgroup gpio_emul Emulated GPIO
 * @ingroup io_emulators
 * @ingroup gpio_interface
 * @{
 *
 * Behaviour of emulated GPIO is application-defined. As-such, each
 * application may
 *
 * - define a Device Tree overlay file to indicate the number of GPIO
 *   controllers as well as the number of pins for each controller
 * - register a callback with the GPIO controller using
 *   @ref gpio_add_callback to emulate "wiring"
 * - asynchronously call @ref gpio_emul_input_set and / or
 *   @ref gpio_emul_input_set_masked in order to emulate GPIO events
 *
 * An example of an appropriate Device Tree overlay file is in
 * tests/drivers/gpio/gpio_basic_api/boards/native_sim.overlay.
 *
 * An example of registering a callback to emulate "wiring" as well as
 * an example of calling @ref gpio_emul_input_set is in the file
 * tests/drivers/gpio/gpio_basic_api/src/main.c .
 */

/**
 * @brief Emulated GPIO input high-impedance (tristate) value
 *
 * Pass to @ref gpio_emul_input_set or @ref gpio_emul_input_set_dt to set an
 * emulated GPIO input pin to the high-impedance (tristate) state. While in this
 * state, reading the pin reflects the configured internal pull-up/pull-down resistor.
 */
#define GPIO_EMUL_INPUT_HI_Z 2

/**
 * @brief Modify the values of one or more emulated GPIO input @p pins
 *
 * Setting values marks the pins as externally driven and clears their
 * high-impedance (tristate) state.
 *
 * @param port The emulated GPIO port
 * @param pins The mask of pins that have changed
 * @param values New values to assign to @p pins
 *
 * @return 0 on success
 * @return -EINVAL if an invalid argument is provided
 */
int gpio_emul_input_set_masked(const struct device *port, gpio_port_pins_t pins,
			      gpio_port_value_t values);

/**
 * @brief Modify the value of one emulated GPIO input @p pin
 *
 * @param port The emulated GPIO port
 * @param pin The pin to modify
 * @param value New values to assign to @p pin (0, 1, or @ref GPIO_EMUL_INPUT_HI_Z)
 *
 * @return 0 on success
 * @return -EINVAL if an invalid argument is provided
 */
int gpio_emul_input_set(const struct device *port, gpio_pin_t pin, int value);

/**
 * @brief Modify the value of one emulated GPIO input pin from a @p gpio_dt_spec
 *
 * This is equivalent to:
 *
 *     gpio_emul_input_set(spec->port, spec->pin, value);
 *
 * @param spec The emulated GPIO specification from devicetree
 * @param value New values to assign to the pin
 *
 * @return a value from gpio_emul_input_set()
 */
static inline int gpio_emul_input_set_dt(const struct gpio_dt_spec *spec, int value)
{
	return gpio_emul_input_set(spec->port, spec->pin, value);
}

/**
 * @brief Read the value of one or more emulated GPIO output @p pins
 *
 * @param port The emulated GPIO port
 * @param pins The mask of pins that have changed
 * @param values A pointer to where the value of @p pins will be stored
 *
 * @return 0 on success
 * @return -EINVAL if an invalid argument is provided
 */
int gpio_emul_output_get_masked(const struct device *port, gpio_port_pins_t pins,
			       gpio_port_value_t *values);

/**
 * @brief Read the value of one emulated GPIO output @p pin
 *
 * @param port The emulated GPIO port
 * @param pin The pin to read
 *
 * @return 0 or 1 on success
 * @return -EINVAL if an invalid argument is provided
 */
static inline int gpio_emul_output_get(const struct device *port, gpio_pin_t pin)
{
	int ret;
	gpio_port_value_t values;

	ret = gpio_emul_output_get_masked(port, BIT(pin), &values);
	if (ret == 0) {
		ret = (values & BIT(pin)) ? 1 : 0;
	}

	return ret;
}

/**
 * @brief Read the value of one emulated GPIO output pin from a @p gpio_dt_spec
 *
 * This is equivalent to:
 *
 *     gpio_emul_output_get(spec->port, spec->pin);
 *
 * @param spec The emulated GPIO specification from devicetree
 *
 * @return a value from gpio_emul_output_get()
 */
static inline int gpio_emul_output_get_dt(const struct gpio_dt_spec *spec)
{
	return gpio_emul_output_get(spec->port, spec->pin);
}

/**
 * @brief Get @p flags for a given emulated GPIO @p pin
 *
 * For more information on available flags, see @ref gpio_interface.
 *
 * @param port The emulated GPIO port
 * @param pin The pin to retrieve @p flags for
 * @param flags a pointer to where the flags for @p pin will be stored
 *
 * @return 0 on success
 * @return -EINVAL if an invalid argument is provided
 */
int gpio_emul_flags_get(const struct device *port, gpio_pin_t pin, gpio_flags_t *flags);

/**
 * @brief Get @p flags for a given emulated GPIO pin from a @p gpio_dt_spec
 *
 * This is equivalent to:
 *
 *     gpio_emul_flags_get(spec->port, spec->pin, flags);
 *
 * For more information on available flags, see @ref gpio_interface.
 *
 * @param spec The emulated GPIO specification from devicetree
 * @param flags a pointer to where the flags for the pin will be stored
 *
 * @return a value from gpio_emul_flags_get()
 */
static inline int gpio_emul_flags_get_dt(const struct gpio_dt_spec *spec, gpio_flags_t *flags)
{
	return gpio_emul_flags_get(spec->port, spec->pin, flags);
}

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_GPIO_GPIO_EMUL_H_ */
