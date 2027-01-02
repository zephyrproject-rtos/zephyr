/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for the extended API of the TLV320AIC3104 and TLV320AIC3106 audio codecs
 * @ingroup tlv320aic3104_interface
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_AUDIO_TLV320AIC3104_H_
#define ZEPHYR_INCLUDE_DRIVERS_AUDIO_TLV320AIC3104_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/audio/codec.h>
#include <zephyr/device.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup tlv320aic3104_interface TLV320AIC3104 and TLV320AIC3106
 * @ingroup audio_codec_interface_ext
 * @since 4.6
 * @version 0.1.0
 * @brief Terminal indexes and automatic gain control of the TI TLV320AIC3104 and TLV320AIC3106
 * audio codecs
 * @{
 */

/** @brief Input terminals for audio_codec_route_input() */
enum tlv320aic3104_input {
	TLV320AIC3104_INPUT_LINE1 = 0, /**< MIC1/LINE1 pins */
	TLV320AIC3104_INPUT_LINE2 = 1, /**< MIC2/LINE2 pins */

	/** TLV320AIC3106: LINE1 pins */
	TLV320AIC3106_INPUT_LINE1 = TLV320AIC3104_INPUT_LINE1,
	/** TLV320AIC3106: MIC3 pins, on the registers of the TLV320AIC3104 LINE2 */
	TLV320AIC3106_INPUT_MIC3 = TLV320AIC3104_INPUT_LINE2,
	/** TLV320AIC3106: LINE2 pins. The TLV320AIC3104 returns -ENOTSUP. */
	TLV320AIC3106_INPUT_LINE2 = 2,

	/**
	 * Left MIC1/LINE1 pin, on the left ADC the same as LINE1. On AUDIO_CHANNEL_ALL one
	 * microphone feeds both ADCs. Both parts have it.
	 */
	TLV320AIC3104_INPUT_MIC1L = 3,
};

/** @brief Output terminals for audio_codec_route_output() */
enum tlv320aic3104_output {
	TLV320AIC3104_OUTPUT_HP = 0,  /**< HPLOUT and HPROUT high-power outputs */
	TLV320AIC3104_OUTPUT_LOP = 1, /**< LEFT_LOP and RIGHT_LOP line outputs */
};

/**
 * @brief Automatic gain control (AGC) of one ADC channel
 *
 * A value that is not listed is refused.
 */
struct tlv320aic3104_agc {
	/** Run the AGC. When false, the other members are ignored. */
	bool enable;
	/**
	 * Average output level to hold, in 0.1 dB relative to full scale:
	 * -55, -80, -100, -120, -140, -170, -200 or -240
	 */
	int16_t target_level;
	/** Highest gain to apply, in 0.1 dB: 0 to 595 in steps of 5 */
	uint16_t max_gain;
	/** Time constant of a gain reduction in ms: 8, 11, 16 or 20 */
	uint8_t attack_ms;
	/** Time constant of a gain increase in ms: 100, 200, 400 or 500 */
	uint16_t decay_ms;
	/**
	 * Level in dB relative to full scale below which the input counts as silence and the
	 * gain returns to 0 dB: an even number from -30 to -90, or 0 for no noise gate
	 */
	int8_t noise_threshold;
	/** Hysteresis of the noise gate in dB: 1, 2 or 3, or 0 for none */
	uint8_t noise_hysteresis;
	/**
	 * Time below the threshold before the noise gate closes, in us: 0, 500, 1000, 2000, 4000,
	 * 8000, 16000, 32000 or a multiple of 64000 up to 1536000
	 */
	uint32_t noise_debounce_us;
	/**
	 * Time above the threshold before the noise gate opens, in us: 0, 500, 1000, 2000, 4000,
	 * 8000, 16000 or 32000
	 */
	uint32_t signal_debounce_us;
};

/**
 * @brief Set up the automatic gain control of the ADC
 *
 * The setting replaces the agc- devicetree properties. It does not depend on the selected
 * input, and audio_codec_configure() keeps it.
 *
 * While the AGC runs it owns the PGA gain. A gain set with AUDIO_PROPERTY_INPUT_VOLUME is kept
 * and applies when the AGC is switched off. The attenuation of a volume below 0 dB sits before
 * the PGA and applies at once.
 *
 * Do not call it from an interrupt handler.
 *
 * @param dev Codec device
 * @param channel AUDIO_CHANNEL_FRONT_LEFT, AUDIO_CHANNEL_FRONT_RIGHT or AUDIO_CHANNEL_ALL
 * @param agc Setting to apply
 *
 * @retval 0 Success
 * @retval -EINVAL @p agc is NULL or holds a value that is not listed. Nothing has changed.
 * @retval -ENOTSUP The channel is not one of the above
 * @retval -ENODEV The codec has supplies in devicetree and is suspended, or not configured since
 *         boot or resume. Nothing has changed.
 * @retval -errno Other negative errno code of a failed I2C transfer. The AGC of the channel that
 *         failed is off, or keeps its old setting when it could not be switched off.
 */
int tlv320aic3104_agc_set(const struct device *dev, audio_channel_t channel,
			  const struct tlv320aic3104_agc *agc);

/**
 * @brief Read the gain that the automatic gain control applies now
 *
 * The value has no meaning while the noise gate is closed.
 *
 * Do not call it from an interrupt handler.
 *
 * @param dev Codec device
 * @param channel AUDIO_CHANNEL_FRONT_LEFT or AUDIO_CHANNEL_FRONT_RIGHT
 * @param[out] gain Gain in 0.1 dB, -120 to 595
 *
 * @retval 0 Success
 * @retval -EINVAL @p gain is NULL or @p channel is AUDIO_CHANNEL_ALL
 * @retval -ENOTSUP The channel is not one of the above
 * @retval -ENODEV The codec has supplies in devicetree and is suspended, or not configured since
 *         boot or resume
 * @retval -ENODATA The AGC of the channel is off or capture does not run
 * @retval -errno Other negative errno code of a failed I2C transfer
 */
int tlv320aic3104_agc_gain_get(const struct device *dev, audio_channel_t channel, int *gain);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_AUDIO_TLV320AIC3104_H_ */
