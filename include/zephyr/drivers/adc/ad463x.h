/*
 * Copyright (c) 2026 Analog Devices, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_ADC_AD463X_H_
#define ZEPHYR_INCLUDE_DRIVERS_ADC_AD463X_H_

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <zephyr/device.h>

/**
 * @file
 * @brief AD4630 / AD4631 / AD4632 offload capture API
 *
 * Besides the standard ADC API, the driver exposes block capture straight
 * from the AXI DMAC: CNV runs at the rate set by the "cnv" pwms entry and
 * every conversion is stored, with no per-sample CPU work.
 */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief AD463x ADC driver API
 * @defgroup ad463x_interface AD463x ADC driver API
 * @ingroup adc_interface
 * @{
 */

/** Bytes per frame: one 32-bit word per channel, channel 0 first. */
#define AD463X_FRAME_BYTES 8

/**
 * @brief Capture consecutive conversions into a buffer.
 *
 * Starts conversions, stores len / AD463X_FRAME_BYTES frames (at most 65535)
 * and stops again. Conversions between two calls are not captured.
 * Decode each word with ad463x_raw_to_code().
 *
 * @param dev AD463x device.
 * @param buf Destination, aligned to the data cache line size.
 * @param len Size of @p buf in bytes, a multiple of the data cache line size.
 *
 * @retval >0 Number of bytes written.
 * @retval -EINVAL @p buf or @p len violates the rules above, or @p len is
 *         smaller than one frame.
 * @retval -ETIMEDOUT The DMA did not complete.
 * @retval -errno Other negative errno on failure.
 */
ssize_t ad463x_read_buffer(const struct device *dev, void *buf, size_t len);

/**
 * @brief Convert one captured word to a signed code.
 *
 * @param dev AD463x device.
 * @param word Word from a buffer filled by ad463x_read_buffer().
 *
 * @return Code with ad463x_get_real_bits() significant bits.
 */
int32_t ad463x_raw_to_code(const struct device *dev, uint32_t word);

/**
 * @brief Number of significant bits in a code for the configured output mode.
 *
 * @param dev AD463x device.
 *
 * @return Resolution in bits.
 */
uint8_t ad463x_get_real_bits(const struct device *dev);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_ADC_AD463X_H_ */
