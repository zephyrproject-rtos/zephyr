/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_AUDIO_TLV320AIC3104_PRIV_H_
#define ZEPHYR_DRIVERS_AUDIO_TLV320AIC3104_PRIV_H_

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/audio/codec.h>
#include <zephyr/device.h>
#include <zephyr/drivers/audio/tlv320aic3104.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/kernel.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Register map */

#define PAGE_CONTROL_ADDR 0x00U

#define SOFT_RESET_ADDR   0x01U
#define SOFT_RESET_ASSERT 0x80U

#define CODEC_DATAPATH_SETUP 0x07U

#define ASI_CTRL_A          0x08U
#define ASI_CTRL_A_HIZ_DOUT 0x20U

#define ASI_CTRL_A_BCLK_OUTPUT 0x80U
#define ASI_CTRL_A_WCLK_OUTPUT 0x40U
#define ASI_CTRL_A_CLK_KEEP_ON 0x10U

#define ASI_CTRL_B 0x09U

#define ASI_CTRL_B_MODE_I2S             0x00U
#define ASI_CTRL_B_MODE_RIGHT_JUSTIFIED 0x80U
#define ASI_CTRL_B_MODE_LEFT_JUSTIFIED  0xC0U

#define ASI_CTRL_B_WORDLEN_16 0x00U
#define ASI_CTRL_B_WORDLEN_20 0x10U
#define ASI_CTRL_B_WORDLEN_24 0x20U
#define ASI_CTRL_B_WORDLEN_32 0x30U

#define ASI_CTRL_C                   0x0AU
#define CODEC_FILTER                 0x0CU
#define ADC_HPF_CORNER_MASK          0x03U
#define ADC_HPF_LEFT_SHIFT           6U
#define ADC_HPF_RIGHT_SHIFT          4U
#define HEADSET_DETECT_B             0x0EU
#define HEADSET_DETECT_B_AC_COUPLED  0x80U
#define HEADSET_DETECT_B_PSEUDO_DIFF 0x08U

#define NDAC_NADC  0x02U
#define PLL_PROG_A 0x03U
#define PLL_PROG_B 0x04U
#define PLL_PROG_C 0x05U
#define PLL_PROG_D 0x06U

#define CODEC_DATAPATH_FSREF_FAMILY_BIT 0x80U
#define PLL_PROG_E                      0x0BU

#define CODEC_CLKIN_SRC             0x65U
#define R101_CODEC_CLKIN_PLLDIV_OUT 0x00U
#define R101_CODEC_CLKIN_CLKDIV_OUT 0x01U

#define R3_PLL_ENABLE_BIT 0x80U

#define DAC_POWER_DRV 0x25U
#define DAC_POWER_ON  0xC0U

#define HP_OUTPUT_STAGE    0x28U
#define HP_OUTPUT_CM_SHIFT 6U

#define OUTPUT_POP_REDUCTION 0x2AU

#define OUTPUT_POP_800MS_BG 0x92U

#define LEFT_DAC_VOL                     0x2BU
#define RIGHT_DAC_VOL                    0x2CU
#define DAC_L1_TO_HPLOUT_VOL             0x2FU
#define HP_LEVEL_0DB_UNMUTED_POWERED     0x09U
#define HPRCOM_LEVEL                     0x48U
#define HPRCOM_LEVEL_0DB_UNMUTED_POWERED 0x09U
#define HPLOUT_LEVEL                     0x33U
#define DAC_R1_TO_HPROUT_VOL             0x40U
#define HPROUT_LEVEL                     0x41U

#define DAC_VOL_0DB  0x00U
#define DAC_VOL_MUTE 0x80U

#define DAC_TO_OUT_ROUTED_0DB         0x80U
#define DAC_TO_OUT_ROUTE_BIT          0x80U
#define CODEC_VOLUME_ATTEN_MAX        117
#define CODEC_VOLUME_GAIN_MAX         9
#define OUTPUT_LEVEL_GAIN_SHIFT       4
#define DAC_TO_OUT_ROUTED_MUTE        0xF6U
#define DAC_L1_TO_LEFT_LOP_VOL        0x52U
#define LOP_LEVEL_0DB_UNMUTED_POWERED 0x09U
#define LEFT_LOP_LEVEL                0x56U
#define DAC_R1_TO_RIGHT_LOP_VOL       0x5CU
#define RIGHT_LOP_LEVEL               0x5DU
#define DAC_QUIESCENT                 0x6DU

#define CODEC_DATAPATH_DAC_STEREO      0x0AU
#define CODEC_DATAPATH_DAC_MONO        0x1EU
#define CODEC_DATAPATH_MODE_FIELD_MASK 0x1EU

#define LEFT_ADC_PGA_GAIN  0x0FU
#define RIGHT_ADC_PGA_GAIN 0x10U
#define ADC_PGA_MUTE       0x80U

#define ADC_PGA_GAIN_MAX_CODE 0x77U

#define MIC2_LINE2_TO_LADC      0x11U
#define MIC2_LINE2_TO_RADC      0x12U
#define LINE2_TO_ADC_STEREO_L   0x0FU
#define LINE2_TO_ADC_STEREO_R   0xF0U
#define LINE2_TO_ADC_DISCONNECT 0xFFU

/* Input level control codes, in steps of -1.5 dB. 9 to 14 are reserved. */
#define ADC_LEVEL_MAX_CODE   8U
#define ADC_LEVEL_MONO_CODE  4U
#define ADC_LEVEL_DISCONNECT 15U

#define LINE1L_TO_LADC_CTRL   0x13U
#define LINE1R_TO_RADC_CTRL   0x16U
#define ADC_CHANNEL_POWER_BIT 0x04U

/* The left MIC1/LINE1 pin on the right ADC */
#define MIC1L_TO_RADC_CTRL 0x18U

/* AGC of each ADC: control registers A, B and C follow each other */
#define LEFT_AGC_CTRL_A          0x1AU
#define RIGHT_AGC_CTRL_A         0x1DU
#define LEFT_AGC_GAIN            0x20U
#define RIGHT_AGC_GAIN           0x21U
#define LEFT_AGC_DEBOUNCE        0x22U
#define RIGHT_AGC_DEBOUNCE       0x23U
#define AGC_ENABLE               0x80U
#define AGC_TARGET_SHIFT         4U
#define AGC_ATTACK_SHIFT         2U
#define AGC_MAX_GAIN_SHIFT       1U
#define AGC_HYSTERESIS_SHIFT     6U
#define AGC_NOISE_SHIFT          1U
#define AGC_NOISE_DEBOUNCE_SHIFT 3U

/* TLV320AIC3106 only, reserved on the TLV320AIC3104 */
#define AIC3106_LINE2L_TO_LADC 0x14U
#define AIC3106_LINE2R_TO_RADC 0x17U

/* Level field of LINE1, and of the TLV320AIC3106 LINE2 */
#define ADC_LEVEL_FIELD_MASK  0x78U
#define ADC_LEVEL_FIELD_SHIFT 3

#define MICBIAS_CTRL 0x19U
#define MICBIAS_OFF  0x00U
#define MICBIAS_2V   0x40U
#define MICBIAS_2V5  0x80U
#define MICBIAS_AVDD 0xC0U

#define HP_OUTPUT_DRIVER_CTRL                 0x26U
#define HP_OUTPUT_DRIVER_SHORT_CCT_PROTECT_EN 0x04U
#define HP_OUTPUT_DRIVER_HPRCOM_MODE_MASK     0x38U
#define HP_OUTPUT_DRIVER_HPRCOM_MODE_VCM      0x08U

#define STICKY_INTERRUPT_FLAGS                0x60U
#define STICKY_INTERRUPT_FLAGS_SHORT_CCT_MASK 0xF0U

/* Shared instance state */

static inline int tlv320aic3104_channel_to_lr(audio_channel_t channel, bool *do_left,
					      bool *do_right)
{
	switch (channel) {
	case AUDIO_CHANNEL_FRONT_LEFT:
		*do_left = true;
		*do_right = false;
		break;
	case AUDIO_CHANNEL_FRONT_RIGHT:
		*do_left = false;
		*do_right = true;
		break;
	case AUDIO_CHANNEL_ALL:
		*do_left = true;
		*do_right = true;
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

enum tlv320aic3104_channel_mode {
	TLV320AIC3104_CHANNEL_STEREO = 0,
	TLV320AIC3104_CHANNEL_MONO = 1,
};

struct tlv320aic3104_variant {
	/* LINE2 inputs of their own, beside the pair on R17/R18 */
	bool has_line2_adc;
};

/* AGC setting of one ADC as register values */
struct tlv320aic3104_agc_regs {
	uint8_t ctrl_a;
	uint8_t ctrl_b;
	uint8_t ctrl_c;
	uint8_t debounce;
};

/* Supplies in the order in which they are switched on (SLAS510G section 12) */
enum tlv320aic3104_supply {
	TLV320AIC3104_IOVDD = 0,
	TLV320AIC3104_AVDD = 1,
	TLV320AIC3104_DRVDD = 2,
	TLV320AIC3104_DVDD = 3,
	TLV320AIC3104_SUPPLY_COUNT,
};

struct tlv320aic3104_config {
	const struct tlv320aic3104_variant *variant;
	struct i2c_dt_spec bus;
	struct gpio_dt_spec reset_gpio;

	/* Regulators, NULL for a supply that is not in devicetree */
	const struct device *supplies[TLV320AIC3104_SUPPLY_COUNT];

	/* Rate of a fixed-clock MCLK, 0 without one */
	uint32_t mclk_fixed_hz;
	/* Any other devicetree MCLK provider, NULL without one */
	const struct device *mclk_dev;
	clock_control_subsys_t mclk_subsys;

	uint8_t mic_bias_level;

	uint8_t output_cm;

	uint8_t adc_hpf;

	/* Inputs after boot, TLV320AIC310x_INPUT_* */
	uint8_t input_left;
	uint8_t input_right;

	/* PGA gain after boot, in steps of 0.5 dB */
	uint8_t adc_pga;

	/* AGC of both ADCs after boot */
	struct tlv320aic3104_agc_regs agc;

	bool hprcom_vcm_output;
};

enum tlv320aic3104_adc {
	TLV320AIC3104_ADC_LEFT = 0,
	TLV320AIC3104_ADC_RIGHT = 1,
	TLV320AIC3104_ADC_COUNT,
};

struct tlv320aic3104_adc_state {
	/* TLV320AIC310x_INPUT_* */
	uint8_t input;
	/* Input level control, in steps of -1.5 dB */
	uint8_t atten;
	/* PGA gain without AGC, in steps of 0.5 dB */
	uint8_t pga;
	struct tlv320aic3104_agc_regs agc;
};

struct tlv320aic3104_data {
	struct k_mutex lock;

	/* Supplies that this driver holds on, one bit each */
	uint8_t supplies_on;
	/* False while the supplies are off */
	bool powered;
	/* Set by a suspend and a resume, the one at boot included, until the next configure */
	bool needs_configure;
	/* The supplies were just switched on */
	bool supplies_settling;

	uint8_t page_cache;
	uint8_t channel_mode;

	uint8_t last_dac_vol;
	uint8_t last_routing_vol;
	/* Gain of the output stages in dB, 0 to 9 */
	uint8_t last_output_gain;

	bool input_running;
	bool inputs_configured;
	bool output_running;
	bool outputs_powered;
	bool output_muted;
	uint8_t output_left;
	uint8_t output_right;

	struct tlv320aic3104_adc_state adc[TLV320AIC3104_ADC_COUNT];

	audio_codec_error_callback_t fault_cb;
	uint32_t fault_sticky_errors;
	/* Short flags already reported and still latched in the codec */
	uint8_t fault_seen;
	bool fault_notify;
	/* Thread that runs fault_cb, NULL when none does */
	k_tid_t fault_cb_thread;
};

/* Bus */

bool tlv320aic3104_bus_is_ready(const struct device *dev);

int tlv320aic3104_bus_write_reg(const struct device *dev, uint8_t page, uint8_t addr, uint8_t val);

int tlv320aic3104_bus_update_reg(const struct device *dev, uint8_t page, uint8_t addr, uint8_t mask,
				 uint8_t val);

int tlv320aic3104_bus_read_reg(const struct device *dev, uint8_t page, uint8_t addr, uint8_t *val);

/* Clock (PLL / divider) solver */

struct tlv320aic3104_clock_solution {
	bool pll_enabled;
	uint8_t r2_ndac_nadc;
	uint8_t r3_pll_enable_q_p;
	uint8_t r4_pll_j;
	uint8_t r5_pll_d_msb;
	uint8_t r6_pll_d_lsb;
	uint8_t r7_fsref_family;
	uint8_t r11_pll_r;
	uint8_t r101_codec_clkin_src;
};

int tlv320aic3104_clock_solve(uint32_t mclk_hz, uint32_t sample_rate_hz,
			      struct tlv320aic3104_clock_solution *out);

/* DAI (ASI) solver */

struct tlv320aic3104_dai_solution {
	uint8_t r8_asi_ctrl_a;
	uint8_t r9_asi_ctrl_b;
};

int tlv320aic3104_dai_solve(audio_dai_type_t dai_type, const struct i2s_config *i2s,
			    struct tlv320aic3104_dai_solution *out);

/* Fault reporting */

int tlv320aic3104_fault_init(const struct device *dev);

int tlv320aic3104_fault_register_callback(const struct device *dev,
					  audio_codec_error_callback_t cb);

int tlv320aic3104_fault_clear(const struct device *dev);

int tlv320aic3104_fault_check(const struct device *dev);

int tlv320aic3104_fault_get_errors(const struct device *dev, uint32_t *out_errors);

/* Input path */

int tlv320aic3104_in_set_line2_routing(const struct device *dev, bool is_mono);

int tlv320aic3104_in_route_input(const struct device *dev, audio_channel_t channel, uint32_t input);

int tlv320aic3104_in_set_volume(const struct device *dev, audio_channel_t channel, int gain_didb);

int tlv320aic3104_in_write_agc(const struct device *dev);

int tlv320aic3104_in_start(const struct device *dev);

int tlv320aic3104_in_stop(const struct device *dev);

/* Output path */

/**
 * @brief Apply the devicetree ``hprcom-vcm-output`` board property.
 *
 * No-op unless the property is set. Must run after
 * @ref tlv320aic3104_fault_init, which writes register R38 as a whole byte
 * and would otherwise clear the mode field this sets.
 *
 * @param dev Codec device
 * @return 0 on success, negative errno on a bus failure
 */
int tlv320aic3104_out_init_hprcom(const struct device *dev);

int tlv320aic3104_out_start(const struct device *dev);

int tlv320aic3104_out_stop(const struct device *dev);

int tlv320aic3104_out_set_volume(const struct device *dev, int vol);

int tlv320aic3104_out_set_mute(const struct device *dev, bool mute);

int tlv320aic3104_out_route_output(const struct device *dev, audio_channel_t channel,
				   uint32_t output);

int tlv320aic3104_out_set_channel_mode(const struct device *dev, bool is_mono);

#ifdef __cplusplus
}
#endif

#endif
