/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Public extended API for the Infineon HPPASS SAR ADC driver.
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_ADC_INFINEON_HPPASS_SAR_H_
#define ZEPHYR_INCLUDE_DRIVERS_ADC_INFINEON_HPPASS_SAR_H_

#include <zephyr/device.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Infineon HPPASS SAR ADC extended API
 * @defgroup infineon_hppass_sar_interface Infineon HPPASS SAR ADC
 * @ingroup adc_interface_ext
 * @since 4.5
 * @version 1.0.0
 *
 * @note These vendor functions are not serialized against adc_read() and must
 *       not be called concurrently with an ADC conversion on the same device.
 *       They access the single shared SAR, and a call that overlaps an
 *       in-flight read (including an asynchronous adc_read_async()) can
 *       corrupt the conversion or the FIFO state.  Callers are responsible for
 *       ensuring no conversion is in progress, e.g. by invoking them from the
 *       same thread that performs the reads.  The watermark callback is the
 *       exception: the driver invokes it from its own ISR.
 *
 * @{
 */

/**
 * @brief Read data from a FIFO buffer.
 *
 * Reads up to max_words conversion results from the specified FIFO buffer.
 *
 * @param dev        ADC device (infineon,hppass-sar-adc instance).
 * @param buf_idx    FIFO buffer index (0 to 3, depending on split config).
 * @param data_out   Pointer to the output buffer for 16-bit signed results.
 * @param max_words  Maximum number of words to read.
 *
 * @retval >=0 Number of words actually read.
 * @retval -EINVAL if parameters are invalid.
 * @retval -ENOTSUP if the instance has no fifo node in devicetree.
 */
int adc_ifx_hppass_sar_fifo_read(const struct device *dev, uint8_t buf_idx, int16_t *data_out,
				 uint8_t max_words);

/**
 * @brief Read data and channel IDs from a FIFO buffer.
 *
 * Reads up to max_words results together with the channel identifier that
 * produced each one, so a buffer shared by several sources can be separated.
 * The channel ID is the ADC channel number. A FIR output is tagged 30/31 on
 * HPPASS v1 and 36/37 on v3.
 * The fifo-chan-id property must be enabled on the SAR ADC node for channel IDs
 * to be present in the FIFO data.
 *
 * @param dev         ADC device (infineon,hppass-sar-adc instance).
 * @param buf_idx     FIFO buffer index (0 to 3, depending on split config).
 * @param data_out    Pointer to the output buffer for 16-bit signed results.
 * @param chan_id_out Pointer to the output buffer for channel ID values.
 * @param max_words   Maximum number of words to read.
 *
 * @retval >=0 Number of words actually read.
 * @retval -EINVAL if parameters are invalid.
 * @retval -ENOTSUP if the instance has no fifo node in devicetree, or fifo-chan-id
 *         is not enabled on the SAR ADC node.
 */
int adc_ifx_hppass_sar_fifo_read_chan_id(const struct device *dev, uint8_t buf_idx,
					 int16_t *data_out, uint8_t *chan_id_out,
					 uint8_t max_words);

/**
 * @brief Get the current fill level of a FIFO buffer.
 *
 * Returns the number of data words currently stored in the specified
 * FIFO buffer.
 *
 * @param dev      ADC device (infineon,hppass-sar-adc instance).
 * @param buf_idx  FIFO buffer index (0 to 3, depending on split config).
 * @param size     Pointer to store the number of words in the buffer.
 *
 * @retval 0 on success.
 * @retval -EINVAL if parameters are invalid.
 * @retval -ENOTSUP if the instance has no fifo node in devicetree.
 */
int adc_ifx_hppass_sar_fifo_get_size(const struct device *dev, uint8_t buf_idx, uint8_t *size);

/** @brief Bit set in @a fifo_status when FIFO buffer @a n reached its watermark. */
#define ADC_IFX_HPPASS_SAR_FIFO_STATUS(n) BIT(n)

/**
 * @brief FIFO watermark interrupt callback type.
 *
 * Called from ISR context when a FIFO watermark interrupt fires.  After the
 * callback returns, the driver drops just enough from each flagged buffer to
 * fall below its watermark so the level interrupt does not re-assert at once;
 * up to (level - 1) words may remain.  @a fifo_status can flag more than one
 * buffer.
 *
 * @param dev          ADC device.
 * @param fifo_status  One ADC_IFX_HPPASS_SAR_FIFO_STATUS() bit per buffer at its watermark.
 * @param user_data    User data passed to adc_ifx_hppass_sar_fifo_set_callback().
 */
typedef void (*adc_ifx_hppass_sar_fifo_callback_t)(const struct device *dev, uint32_t fifo_status,
						   void *user_data);

/**
 * @brief Register a callback for FIFO watermark interrupts.
 *
 * When a FIFO buffer fill level reaches its configured threshold, the
 * registered callback is invoked from ISR context with the FIFO interrupt
 * status bitmask.
 *
 * @param dev        ADC device (infineon,hppass-sar-adc instance).
 * @param callback   Callback function, or NULL to unregister.
 * @param user_data  Pointer passed to the callback.
 *
 * @retval 0 on success.
 * @retval -ENOTSUP if the instance has no fifo node in devicetree.
 */
int adc_ifx_hppass_sar_fifo_set_callback(const struct device *dev,
					 adc_ifx_hppass_sar_fifo_callback_t callback,
					 void *user_data);

/**
 * @brief Read the next new output of a FIR filter.
 *
 * Returns a filter result once and marks it consumed; a second read with no
 * conversion in between returns -EAGAIN.  FIR output is signed, unlike a plain
 * single-ended channel result.
 *
 * @param dev      ADC device (infineon,hppass-sar-adc instance).
 * @param fir_idx  Filter index, 0 or 1.
 * @param result   Pointer to store the filtered value.
 *
 * @retval 0 on success.
 * @retval -EINVAL if parameters are invalid.
 * @retval -EAGAIN if no new result is available yet, e.g. during the wait-tap-init
 *         warm-up or before the next conversion.
 * @retval -ENOTSUP if the instance has no matching fir-N node in devicetree.
 */
int adc_ifx_hppass_sar_fir_read(const struct device *dev, uint8_t fir_idx, int16_t *result);

/**
 * @brief Load new coefficients into a FIR filter.
 *
 * Coefficients are Q1.15 two's complement, so the value is the fraction scaled
 * by 32768 (2^15): 0.25 is 0x2000 and -0.25 is 0xE000.  The sum of their absolute
 * values must stay below 8 or the 16-bit result overflows.
 *
 * Waits for an adc_read() in progress, then is refused while the AC is running
 * or the SAR is converting, in which case nothing is written and the filter
 * keeps its current coefficients. Not callable from an ISR.
 *
 * The filter always runs 16 taps, so a shorter response is padded with zeros.
 *
 * @warning A hardware-triggered group can still convert while the taps are
 *          written, so one filter output may mix old and new coefficients.
 *
 * @param dev       ADC device (infineon,hppass-sar-adc instance).
 * @param fir_idx   Filter index, 0 or 1.
 * @param coef      Coefficient array, copied before use.
 * @param num_coef  Number of coefficients supplied, 1 to 16.
 *
 * @retval 0 on success.
 * @retval -EINVAL if parameters are invalid or the absolute values sum to 8 or
 *         more; the filter keeps its current coefficients.
 * @retval -ENOTSUP if the instance has no matching fir-N node in devicetree.
 * @retval -EBUSY if the AC is running or the SAR is converting.
 */
int adc_ifx_hppass_sar_fir_set_coefficients(const struct device *dev, uint8_t fir_idx,
					    const int16_t *coef, size_t num_coef);

/**
 * @brief Read back the coefficients currently programmed into a FIR filter.
 *
 * Waits for an adc_read() in progress. Not callable from an ISR.
 *
 * @param dev       ADC device (infineon,hppass-sar-adc instance).
 * @param fir_idx   Filter index, 0 or 1.
 * @param coef      Output array for the coefficients.
 * @param num_coef  Must be 16, the full tap set the filter holds.
 *
 * @retval 0 on success.
 * @retval -EINVAL if parameters are invalid.
 * @retval -ENOTSUP if the instance has no matching fir-N node in devicetree.
 */
int adc_ifx_hppass_sar_fir_get_coefficients(const struct device *dev, uint8_t fir_idx,
					    int16_t *coef, size_t num_coef);

/**
 * @brief FIR result interrupt callback type.
 *
 * Called from ISR context when a filter is enabled with result-interrupt.
 * That is once per conversion of the source channel, so prefer
 * routing the filter to a FIFO buffer when sampling continuously.
 *
 * @param dev        ADC device.
 * @param fir_mask   Bit 0 for FIR 0, bit 1 for FIR 1.
 * @param user_data  User data passed to adc_ifx_hppass_sar_fir_set_callback().
 */
typedef void (*adc_ifx_hppass_sar_fir_callback_t)(const struct device *dev, uint32_t fir_mask,
						  void *user_data);

/**
 * @brief Register a callback for FIR result interrupts.
 *
 * @param dev        ADC device (infineon,hppass-sar-adc instance).
 * @param callback   Callback function, or NULL to unregister.
 * @param user_data  Pointer passed to the callback.
 *
 * @retval 0 on success.
 * @retval -ENOTSUP if the instance has no fir-N node in devicetree.
 */
int adc_ifx_hppass_sar_fir_set_callback(const struct device *dev,
					adc_ifx_hppass_sar_fir_callback_t callback,
					void *user_data);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_ADC_INFINEON_HPPASS_SAR_H_ */
