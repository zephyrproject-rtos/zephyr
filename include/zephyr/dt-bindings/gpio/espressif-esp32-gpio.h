/*
 * Copyright (c) 2022 Vestas Wind Systems A/S
 * Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_GPIO_ESPRESSIF_ESP32_GPIO_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_GPIO_ESPRESSIF_ESP32_GPIO_H_

/**
 * @name GPIO drive strength flags
 *
 * The drive strength flags are a Zephyr specific extension of the standard GPIO
 * flags specified by the Linux GPIO binding. Only applicable for Espressif
 * ESP32 SoCs.
 *
 * The interface supports two different drive strengths:
 * `DFLT` - The highest drive strength supported by the HW
 * `ALT` - The lowest drive strength supported by the HW
 *
 * @{
 */
/** @cond INTERNAL_HIDDEN */
#define ESP32_GPIO_DS_POS 9
#define ESP32_GPIO_DS_MASK (0x3U << ESP32_GPIO_DS_POS)
/** @endcond */

/** Default drive strength. */
#define ESP32_GPIO_DS_DFLT (0x0U << ESP32_GPIO_DS_POS)

/** Alternative drive strength. */
#define ESP32_GPIO_DS_ALT (0x3U << ESP32_GPIO_DS_POS)

/** @} */

/**
 * @name GPIO pin input/output enable flags
 *
 * These flags allow configuring a pin as input or output while keeping untouched
 * its complementary configuration. By instance, if we configure a GPIO pin as an
 * input and pass the flag ESP32_GPIO_PIN_OUT_EN, the driver will not disable the
 * pin's output buffer. This functionality can be useful to render a pin both an
 * input and output, for diagnose or testing purposes.
 *
 * @{
 */

/** Keep GPIO pin enabled as output */
#define ESP32_GPIO_PIN_OUT_EN (1 << 12)

/** Keep GPIO pin enabled as input.
 *
 * Note that the pin glitch filter state is not preserved implicitly:
 * reconfiguring a pin with ESP32_GPIO_PIN_IN_EN without
 * ESP32_GPIO_PIN_GLITCH_FILTER_EN disables a previously enabled filter.
 */
#define ESP32_GPIO_PIN_IN_EN (1 << 13)

/** @} */

/**
 * @name GPIO sleep hold flag
 *
 * Enable the ESP GPIO pad hold feature for a pin during system sleep.
 *
 * When enabled, the pin state is latched right before the system enters
 * a low power mode, and remains unchanged while the system is sleeping.
 * This ensures the GPIO level is retained even if the peripheral
 * controlling the pin is powered down or its registers lose state.
 *
 * This function works in both input and output modes and is only
 * applicable to output-capable GPIOs.
 *
 * Note: For deep sleep cycles, the automatic hold functionality may not
 * cover the entire period from entering sleep until the application
 * resumes execution. During deep sleep, register states are lost due to
 * reset, and the hold configuration will be released during the driver
 * initialization phase. For outputs where maintaining a stable level is
 * critical (for example, edge-sensitive signals), the application may
 * need to explicitly enable the hold feature using gpio_hold_en() before
 * requesting a power-off. This ensures that the pin state remains held
 * throughout the deep sleep period and until the application is running
 * again.
 *
 * @{
 */

/** Enable GPIO state hold during sleep */
#define ESP32_GPIO_SLEEP_HOLD_EN (1 << 14)

/** @} */

/**
 * @name GPIO input pin glitch filter flag
 *
 * Enable the fixed hardware pin glitch filter (IO_MUX 2-clock synchronizer
 * filter) on a GPIO input pin. Because the input is sampled asynchronously
 * at the active IO_MUX clock rate, pulses shorter than one IO_MUX clock
 * cycle are guaranteed to be filtered out, pulses of two IO_MUX clock cycles
 * or longer are guaranteed to pass, and pulses between one and two cycles
 * depend on the sampling clock phase.
 *
 * The driver leaves the shared IO_MUX clock source unchanged so other IO_MUX
 * consumers are not disturbed. The effective filter window therefore depends
 * on the currently selected IO_MUX clock (for example, APB at 80 MHz on
 * ESP32-S2/S3/C3, or the boot-time XTAL clock on SoCs with a selectable
 * IO_MUX clock such as ESP32-C6/C5/H2/P4/S31).
 *
 * Valid when combined with GPIO_INPUT or ESP32_GPIO_PIN_IN_EN; returns
 * -EINVAL otherwise. Every gpio_pin_configure() call updates the filter state
 * to match this flag, so omitting it (including when reconfiguring with
 * GPIO_OUTPUT | ESP32_GPIO_PIN_IN_EN) disables a previously enabled filter.
 *
 * Only supported on SoCs with pin glitch filter hardware
 * (SOC_GPIO_SUPPORT_PIN_GLITCH_FILTER).
 *
 * @{
 */

/** Enable GPIO input pin glitch filter */
#define ESP32_GPIO_PIN_GLITCH_FILTER_EN (1U << 15)

/** @} */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_GPIO_ESPRESSIF_ESP32_GPIO_H_ */
