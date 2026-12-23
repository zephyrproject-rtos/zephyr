/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for the terminal indexes of the TLV320AIC3104 and TLV320AIC3106 audio codecs
 * @ingroup tlv320aic3104_interface
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_AUDIO_TLV320AIC3104_H_
#define ZEPHYR_INCLUDE_DRIVERS_AUDIO_TLV320AIC3104_H_

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup tlv320aic3104_interface TLV320AIC3104 and TLV320AIC3106
 * @ingroup audio_codec_interface_ext
 * @since 4.6
 * @version 0.1.0
 * @brief Terminal indexes of the TI TLV320AIC3104 and TLV320AIC3106 audio codecs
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

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_DRIVERS_AUDIO_TLV320AIC3104_H_ */
