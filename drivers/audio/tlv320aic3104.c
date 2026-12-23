/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>

#include <zephyr/audio/codec.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/util.h>

#include "tlv320aic3104_priv.h"

#define LOG_LEVEL CONFIG_AUDIO_CODEC_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(tlv320aic3104);

/*
 * Bus access
 */

bool tlv320aic3104_bus_is_ready(const struct device *dev)
{
	const struct tlv320aic3104_config *cfg = dev->config;

	return i2c_is_ready_dt(&cfg->bus);
}

static int ensure_page(const struct device *dev, uint8_t page)
{
	struct tlv320aic3104_data *data = dev->data;
	const struct tlv320aic3104_config *cfg = dev->config;
	int ret;

	if (data->page_cache != page) {
		ret = i2c_reg_write_byte_dt(&cfg->bus, PAGE_CONTROL_ADDR, page);
		if (ret < 0) {
			LOG_ERR("Failed to set page %u: %d", page, ret);
			return ret;
		}
		data->page_cache = page;
	}

	return 0;
}

int tlv320aic3104_bus_write_reg(const struct device *dev, uint8_t page, uint8_t addr, uint8_t val)
{
	const struct tlv320aic3104_config *cfg = dev->config;
	int ret;

	ret = ensure_page(dev, page);
	if (ret < 0) {
		return ret;
	}

	ret = i2c_reg_write_byte_dt(&cfg->bus, addr, val);
	if (ret < 0) {
		LOG_ERR("Failed to write reg 0x%02x: %d", addr, ret);
		return ret;
	}

	return 0;
}

int tlv320aic3104_bus_update_reg(const struct device *dev, uint8_t page, uint8_t addr, uint8_t mask,
				 uint8_t val)
{
	const struct tlv320aic3104_config *cfg = dev->config;
	int ret;

	ret = ensure_page(dev, page);
	if (ret < 0) {
		return ret;
	}

	ret = i2c_reg_update_byte_dt(&cfg->bus, addr, mask, val);
	if (ret < 0) {
		LOG_ERR("Failed to update reg 0x%02x: %d", addr, ret);
		return ret;
	}

	return 0;
}

int tlv320aic3104_bus_read_reg(const struct device *dev, uint8_t page, uint8_t addr, uint8_t *val)
{
	const struct tlv320aic3104_config *cfg = dev->config;
	int ret;

	ret = ensure_page(dev, page);
	if (ret < 0) {
		return ret;
	}

	ret = i2c_reg_read_byte_dt(&cfg->bus, addr, val);
	if (ret < 0) {
		LOG_ERR("Failed to read reg 0x%02x: %d", addr, ret);
		return ret;
	}

	return 0;
}

static int first_error(int first, int ret)
{
	return (first < 0) ? first : ret;
}

/*
 * Clock (PLL / divider) solver
 */

#define MCLK_MIN_HZ 512000U
#define MCLK_MAX_HZ 50000000U

#define FSREF_MAX_HZ 53000U
#define FS_MIN_HZ    8000U

#define FSREF_FRACTIONAL_NCODEC_MIN_HZ 39000U
#define FSREF_PREFERRED_MIN_HZ         39000U

#define FSREF_44K1_HZ 44100U
#define FSREF_48K_HZ  48000U

#define NCODEC_X2_MIN 2U
#define NCODEC_X2_MAX 12U

#define NDAC_NADC_DAC_SHIFT 4U

#define CLKDIV_FSREF_RATIO 128U
#define PLL_FSREF_RATIO    2048U

#define DIVIDER_Q_MIN 2U
#define DIVIDER_Q_MAX 17U

#define PLL_P_MIN 1U
#define PLL_P_MAX 8U
#define PLL_R_MIN 1U
#define PLL_R_MAX 16U
#define PLL_J_MIN 1U
#define PLL_J_MAX 63U

#define PLL_Q_FIELD_MODULUS 16U
#define PLL_P_FIELD_MODULUS 8U
#define PLL_R_FIELD_MODULUS 16U
#define PLL_Q_SHIFT         3U
#define PLL_J_MASK          0x3FU
#define PLL_J_SHIFT         2U
#define PLL_D_MSB_SHIFT     6U
#define PLL_D_LSB_MASK      0x3FU
#define PLL_D_LSB_SHIFT     2U

#define PLL_J_PERF_MIN 4U
#define PLL_D_MAX      9999U
#define PLL_K_SCALE    10000U
#define PLL_K10000_MIN (PLL_J_MIN * PLL_K_SCALE)
#define PLL_K10000_MAX (PLL_J_MAX * PLL_K_SCALE + PLL_D_MAX)

#define PLL_INPUT_OVER_P_MIN_D0_HZ  512000U
#define PLL_INPUT_OVER_P_MIN_DNZ_HZ 10000000U
#define PLL_INPUT_OVER_P_MAX_HZ     20000000U
#define PLL_VCO_MIN_HZ              80000000U
#define PLL_VCO_MAX_HZ              110000000U
#define PLL_J_MAX_D0                55U
#define PLL_J_MAX_DNZ               11U
#define PLL_R_FRACTIONAL            1U

static uint8_t encode_ncodec(int ncodec_x2)
{
	return (uint8_t)(ncodec_x2 - (int)NCODEC_X2_MIN);
}

static uint8_t encode_q(int q)
{
	return (uint8_t)((uint32_t)q % PLL_Q_FIELD_MODULUS);
}

static uint8_t encode_r(int r)
{
	return (uint8_t)((uint32_t)r % PLL_R_FIELD_MODULUS);
}

static uint8_t encode_p(int p)
{
	return (uint8_t)((uint32_t)p % PLL_P_FIELD_MODULUS);
}

static void fill_ncodec_and_fsref_bit(struct tlv320aic3104_clock_solution *out, int ncodec_x2,
				      int64_t fsref_x2)
{
	const uint8_t code = encode_ncodec(ncodec_x2);
	int64_t d_44100 = fsref_x2 - FSREF_44K1_HZ * 2;
	int64_t d_48000 = fsref_x2 - FSREF_48K_HZ * 2;

	out->r2_ndac_nadc = (uint8_t)((code << NDAC_NADC_DAC_SHIFT) | code);

	if (d_44100 < 0) {
		d_44100 = -d_44100;
	}
	if (d_48000 < 0) {
		d_48000 = -d_48000;
	}
	out->r7_fsref_family = (d_44100 <= d_48000) ? CODEC_DATAPATH_FSREF_FAMILY_BIT : 0U;
}

static bool solve_divider(uint32_t mclk_hz, int ncodec_x2, int64_t fsref_x2,
			  struct tlv320aic3104_clock_solution *out)
{
	const int64_t denom = CLKDIV_FSREF_RATIO * fsref_x2;
	int64_t q;

	if ((denom == 0) || (((mclk_hz * 2) % denom) != 0)) {
		return false;
	}

	q = (mclk_hz * 2) / denom;

	if ((q < DIVIDER_Q_MIN) || (q > DIVIDER_Q_MAX)) {
		return false;
	}
	if ((ncodec_x2 % 2) != 0) {
		if ((q % 2) != 0) {
			return false;
		}
		if (fsref_x2 < FSREF_FRACTIONAL_NCODEC_MIN_HZ * 2) {
			return false;
		}
	}

	fill_ncodec_and_fsref_bit(out, ncodec_x2, fsref_x2);
	out->pll_enabled = false;
	out->r3_pll_enable_q_p = (uint8_t)(encode_q((int)q) << PLL_Q_SHIFT);
	out->r4_pll_j = (uint8_t)(PLL_J_MIN << PLL_J_SHIFT);
	out->r5_pll_d_msb = 0U;
	out->r6_pll_d_lsb = 0U;
	out->r11_pll_r = 0U;
	out->r101_codec_clkin_src = R101_CODEC_CLKIN_CLKDIV_OUT;
	return true;
}

static bool pll_limits_met(uint32_t mclk_hz, int p, int r, int64_t k10000)
{
	const int64_t j = k10000 / PLL_K_SCALE;
	const int64_t d = k10000 % PLL_K_SCALE;
	const int64_t vco_x10000_over_p = mclk_hz * k10000 * r;
	const int64_t vco_min = (int64_t)PLL_VCO_MIN_HZ * PLL_K_SCALE * p;
	const int64_t vco_max = (int64_t)PLL_VCO_MAX_HZ * PLL_K_SCALE * p;

	if (d == 0) {
		if ((mclk_hz < (PLL_INPUT_OVER_P_MIN_D0_HZ * (uint32_t)p)) ||
		    (mclk_hz > (PLL_INPUT_OVER_P_MAX_HZ * (uint32_t)p))) {
			return false;
		}
		if ((j < PLL_J_PERF_MIN) || (j > PLL_J_MAX_D0)) {
			return false;
		}
	} else {
		if ((mclk_hz < (PLL_INPUT_OVER_P_MIN_DNZ_HZ * (uint32_t)p)) ||
		    (mclk_hz > (PLL_INPUT_OVER_P_MAX_HZ * (uint32_t)p))) {
			return false;
		}
		if ((j < PLL_J_PERF_MIN) || (j > PLL_J_MAX_DNZ) || (r != (int)PLL_R_FRACTIONAL)) {
			return false;
		}
	}

	return (vco_x10000_over_p >= vco_min) && (vco_x10000_over_p <= vco_max);
}

static bool solve_pll(uint32_t mclk_hz, int ncodec_x2, int64_t fsref_x2,
		      struct tlv320aic3104_clock_solution *out)
{
	for (int p = (int)PLL_P_MIN; p <= (int)PLL_P_MAX; p++) {
		for (int r = (int)PLL_R_MIN; r <= (int)PLL_R_MAX; r++) {
			const int64_t num = ((fsref_x2 * PLL_FSREF_RATIO) / 2) * p * PLL_K_SCALE;
			const int64_t den = mclk_hz * r;
			int64_t k10000;
			int64_t j;
			int64_t d;

			if ((den == 0) || ((num % den) != 0)) {
				continue;
			}

			k10000 = num / den;

			if ((k10000 < PLL_K10000_MIN) || (k10000 > PLL_K10000_MAX)) {
				continue;
			}
			if (!pll_limits_met(mclk_hz, p, r, k10000)) {
				continue;
			}

			j = k10000 / PLL_K_SCALE;
			d = k10000 % PLL_K_SCALE;

			fill_ncodec_and_fsref_bit(out, ncodec_x2, fsref_x2);
			out->pll_enabled = true;
			out->r3_pll_enable_q_p = (uint8_t)(R3_PLL_ENABLE_BIT | encode_p(p));
			out->r4_pll_j = (uint8_t)(((uint32_t)j & PLL_J_MASK) << PLL_J_SHIFT);
			out->r5_pll_d_msb = (uint8_t)((uint32_t)d >> PLL_D_MSB_SHIFT);
			out->r6_pll_d_lsb =
				(uint8_t)(((uint32_t)d & PLL_D_LSB_MASK) << PLL_D_LSB_SHIFT);
			out->r11_pll_r = encode_r(r);
			out->r101_codec_clkin_src = R101_CODEC_CLKIN_PLLDIV_OUT;
			return true;
		}
	}
	return false;
}

enum clock_pass {
	CLOCK_PASS_DIVIDER_PREFERRED,
	CLOCK_PASS_PLL,
	CLOCK_PASS_DIVIDER_LOW_FSREF,
};

static bool solve_any_ncodec(uint32_t mclk_hz, uint32_t sample_rate_hz, enum clock_pass pass,
			     struct tlv320aic3104_clock_solution *out)
{
	for (int ncodec_x2 = (int)NCODEC_X2_MAX; ncodec_x2 >= (int)NCODEC_X2_MIN; ncodec_x2--) {
		const int64_t fsref_x2 = (int64_t)sample_rate_hz * ncodec_x2;
		const bool preferred = fsref_x2 >= FSREF_PREFERRED_MIN_HZ * 2;
		bool solved;

		if (fsref_x2 > FSREF_MAX_HZ * 2) {
			continue;
		}

		switch (pass) {
		case CLOCK_PASS_DIVIDER_PREFERRED:
			solved = preferred && solve_divider(mclk_hz, ncodec_x2, fsref_x2, out);
			break;
		case CLOCK_PASS_PLL:
			solved = solve_pll(mclk_hz, ncodec_x2, fsref_x2, out);
			break;
		case CLOCK_PASS_DIVIDER_LOW_FSREF:
			solved = !preferred && solve_divider(mclk_hz, ncodec_x2, fsref_x2, out);
			break;
		default:
			solved = false;
			break;
		}

		if (solved) {
			return true;
		}
	}

	return false;
}

int tlv320aic3104_clock_solve(uint32_t mclk_hz, uint32_t sample_rate_hz,
			      struct tlv320aic3104_clock_solution *out)
{
	if ((mclk_hz == 0U) || (sample_rate_hz == 0U)) {
		return -EINVAL;
	}
	if ((mclk_hz < MCLK_MIN_HZ) || (mclk_hz > MCLK_MAX_HZ) || (sample_rate_hz < FS_MIN_HZ)) {
		return -ENOTSUP;
	}

	if (solve_any_ncodec(mclk_hz, sample_rate_hz, CLOCK_PASS_DIVIDER_PREFERRED, out) ||
	    solve_any_ncodec(mclk_hz, sample_rate_hz, CLOCK_PASS_PLL, out) ||
	    solve_any_ncodec(mclk_hz, sample_rate_hz, CLOCK_PASS_DIVIDER_LOW_FSREF, out)) {
		return 0;
	}

	return -ENOTSUP;
}

/*
 * DAI (ASI) solver
 */

int tlv320aic3104_dai_solve(audio_dai_type_t dai_type, const struct i2s_config *i2s,
			    struct tlv320aic3104_dai_solution *out)
{
	i2s_fmt_t data_format;
	uint8_t mode;
	uint8_t wordlen;
	uint8_t r8;

	if (out == NULL) {
		return -EINVAL;
	}

	switch (dai_type) {
	case AUDIO_DAI_TYPE_I2S:
		mode = ASI_CTRL_B_MODE_I2S;
		data_format = I2S_FMT_DATA_FORMAT_I2S;
		break;
	case AUDIO_DAI_TYPE_LEFT_JUSTIFIED:
		mode = ASI_CTRL_B_MODE_LEFT_JUSTIFIED;
		data_format = I2S_FMT_DATA_FORMAT_LEFT_JUSTIFIED;
		break;
	case AUDIO_DAI_TYPE_RIGHT_JUSTIFIED:
		mode = ASI_CTRL_B_MODE_RIGHT_JUSTIFIED;
		data_format = I2S_FMT_DATA_FORMAT_RIGHT_JUSTIFIED;
		break;
	case AUDIO_DAI_TYPE_PCM:
	case AUDIO_DAI_TYPE_PCMA:
	case AUDIO_DAI_TYPE_PCMB:
	case AUDIO_DAI_TYPE_INVALID:
	default:
		return -ENOTSUP;
	}

	/* The codec sends MSB first and cannot invert either clock (SLAS510G 10.3.2) */
	if (i2s->format != data_format) {
		LOG_ERR("Unsupported I2S format 0x%x for DAI type %d", i2s->format, (int)dai_type);
		return -ENOTSUP;
	}
	if ((dai_type != AUDIO_DAI_TYPE_I2S) && (i2s->channels != 2U)) {
		LOG_ERR("Unsupported channel count %u for DAI type %d", i2s->channels,
			(int)dai_type);
		return -ENOTSUP;
	}

	switch (i2s->word_size) {
	case 16:
		wordlen = ASI_CTRL_B_WORDLEN_16;
		break;
	case 20:
		wordlen = ASI_CTRL_B_WORDLEN_20;
		break;
	case 24:
		wordlen = ASI_CTRL_B_WORDLEN_24;
		break;
	case 32:
		wordlen = ASI_CTRL_B_WORDLEN_32;
		break;
	default:
		return -ENOTSUP;
	}

	r8 = ASI_CTRL_A_HIZ_DOUT;
	if ((i2s->options & I2S_OPT_BIT_CLK_TARGET) == 0) {
		r8 |= ASI_CTRL_A_BCLK_OUTPUT | ASI_CTRL_A_CLK_KEEP_ON;
	}
	if ((i2s->options & I2S_OPT_FRAME_CLK_TARGET) == 0) {
		r8 |= ASI_CTRL_A_WCLK_OUTPUT | ASI_CTRL_A_CLK_KEEP_ON;
	}

	out->r8_asi_ctrl_a = r8;
	out->r9_asi_ctrl_b = (uint8_t)(mode | wordlen);
	return 0;
}

/*
 * Fault reporting
 */

int tlv320aic3104_fault_init(const struct device *dev)
{
	/*
	 * Limit the current of a shorted output. The other mode, D1 set, powers the driver
	 * down until software cycles it (SLAS510G 10.3.10).
	 */
	return tlv320aic3104_bus_write_reg(dev, 0, HP_OUTPUT_DRIVER_CTRL,
					   HP_OUTPUT_DRIVER_SHORT_CCT_PROTECT_EN);
}

/*
 * SLAS510G does not say whether a read clears the short flags. The second read
 * gives the flags that stay latched, which are no news when read again.
 */
static int read_short_flags(const struct device *dev, uint8_t *latched, uint8_t *kept)
{
	int ret;

	*latched = 0U;
	*kept = 0U;
	ret = tlv320aic3104_bus_read_reg(dev, 0, STICKY_INTERRUPT_FLAGS, latched);
	if (ret < 0) {
		return ret;
	}
	*latched &= STICKY_INTERRUPT_FLAGS_SHORT_CCT_MASK;
	if (*latched == 0U) {
		return 0;
	}

	ret = tlv320aic3104_bus_read_reg(dev, 0, STICKY_INTERRUPT_FLAGS, kept);
	if (ret < 0) {
		return ret;
	}
	*kept &= STICKY_INTERRUPT_FLAGS_SHORT_CCT_MASK;

	return 0;
}

int tlv320aic3104_fault_register_callback(const struct device *dev, audio_codec_error_callback_t cb)
{
	struct tlv320aic3104_data *data = dev->data;

	data->fault_cb = cb;
	return 0;
}

int tlv320aic3104_fault_clear(const struct device *dev)
{
	struct tlv320aic3104_data *data = dev->data;
	uint8_t latched;
	uint8_t kept;
	int ret;

	if (data->outputs_powered) {
		ret = read_short_flags(dev, &latched, &kept);
		if (ret < 0) {
			return ret;
		}
		data->fault_seen = kept;
	}

	data->fault_sticky_errors = 0;
	data->fault_notify = false;
	return 0;
}

int tlv320aic3104_fault_check(const struct device *dev)
{
	struct tlv320aic3104_data *data = dev->data;
	uint8_t latched;
	uint8_t kept;
	uint8_t fresh;
	int ret;

	ret = read_short_flags(dev, &latched, &kept);
	fresh = (latched | kept) & (uint8_t)~data->fault_seen;
	if (ret == 0) {
		data->fault_seen = kept;
	}
	if (fresh == 0U) {
		return ret;
	}

	data->fault_sticky_errors |= AUDIO_CODEC_ERROR_OVERCURRENT;
	if (data->fault_cb_thread == k_current_get()) {
		/* No nested callback: a flag that stays latched is reported by the next call */
		data->fault_seen &= (uint8_t)~fresh;
	} else {
		data->fault_notify = true;
	}

	return ret;
}

int tlv320aic3104_fault_get_errors(const struct device *dev, uint32_t *out_errors)
{
	const struct tlv320aic3104_data *data = dev->data;

	if (out_errors == NULL) {
		return -EINVAL;
	}

	*out_errors = data->fault_sticky_errors;
	return 0;
}

/*
 * Input path
 */

struct adc_side {
	enum tlv320aic3104_adc adc;
	uint8_t pga_reg;
	uint8_t line2_reg;
	uint8_t line2_stereo_val;
	uint8_t line1_reg;
	uint8_t mic1l_reg;
	uint8_t aic3106_line2_reg;
	uint8_t agc_reg;
	uint8_t agc_gain_reg;
	uint8_t agc_debounce_reg;
};

static const struct adc_side k_adc_left = {
	.adc = TLV320AIC3104_ADC_LEFT,
	.pga_reg = LEFT_ADC_PGA_GAIN,
	.line2_reg = MIC2_LINE2_TO_LADC,
	.line2_stereo_val = LINE2_TO_ADC_STEREO_L,
	.line1_reg = LINE1L_TO_LADC_CTRL,
	/* The left ADC has one connection to the pin */
	.mic1l_reg = LINE1L_TO_LADC_CTRL,
	.aic3106_line2_reg = AIC3106_LINE2L_TO_LADC,
	.agc_reg = LEFT_AGC_CTRL_A,
	.agc_gain_reg = LEFT_AGC_GAIN,
	.agc_debounce_reg = LEFT_AGC_DEBOUNCE,
};

static const struct adc_side k_adc_right = {
	.adc = TLV320AIC3104_ADC_RIGHT,
	.pga_reg = RIGHT_ADC_PGA_GAIN,
	.line2_reg = MIC2_LINE2_TO_RADC,
	.line2_stereo_val = LINE2_TO_ADC_STEREO_R,
	.line1_reg = LINE1R_TO_RADC_CTRL,
	.mic1l_reg = MIC1L_TO_RADC_CTRL,
	.aic3106_line2_reg = AIC3106_LINE2R_TO_RADC,
	.agc_reg = RIGHT_AGC_CTRL_A,
	.agc_gain_reg = RIGHT_AGC_GAIN,
	.agc_debounce_reg = RIGHT_AGC_DEBOUNCE,
};

static uint8_t line2_adc_val(const struct adc_side *side, uint8_t atten, bool is_mono)
{
	uint8_t level = atten;
	uint8_t unused_pin = side->line2_stereo_val;

	if (is_mono) {
		level = MIN(ADC_LEVEL_MONO_CODE + atten, ADC_LEVEL_MAX_CODE);
		unused_pin = 0U;
	}

	/* Left pin in D7-D4, right pin in D3-D0 */
	return (uint8_t)((level << 4) | level | unused_pin);
}

static int write_line2_routing(const struct device *dev, const struct adc_side *side, bool is_mono)
{
	const struct tlv320aic3104_data *data = dev->data;
	const struct tlv320aic3104_adc_state *adc = &data->adc[side->adc];
	uint8_t val = LINE2_TO_ADC_DISCONNECT;

	if (adc->input == TLV320AIC3104_INPUT_LINE2) {
		val = line2_adc_val(side, adc->atten, is_mono);
	}

	return tlv320aic3104_bus_write_reg(dev, 0, side->line2_reg, val);
}

int tlv320aic3104_in_set_line2_routing(const struct device *dev, bool is_mono)
{
	const int ret = write_line2_routing(dev, &k_adc_left, is_mono);

	return first_error(ret, write_line2_routing(dev, &k_adc_right, is_mono));
}

static int set_adc_power(const struct device *dev, uint8_t addr, bool on)
{
	return tlv320aic3104_bus_update_reg(dev, 0, addr, ADC_CHANNEL_POWER_BIT,
					    on ? ADC_CHANNEL_POWER_BIT : 0);
}

static int set_level_field(const struct device *dev, uint8_t addr, uint8_t level)
{
	return tlv320aic3104_bus_update_reg(dev, 0, addr, ADC_LEVEL_FIELD_MASK,
					    (uint8_t)(level << ADC_LEVEL_FIELD_SHIFT));
}

static bool input_is_supported(const struct device *dev, uint32_t input)
{
	const struct tlv320aic3104_config *cfg = dev->config;

	switch (input) {
	case TLV320AIC3104_INPUT_LINE1:
	case TLV320AIC3104_INPUT_LINE2:
	case TLV320AIC3104_INPUT_MIC1L:
		return true;
	case TLV320AIC3106_INPUT_LINE2:
		return cfg->variant->has_line2_adc;
	default:
		return false;
	}
}

/* Register with the level field of an input, 0 for the pin pair on R17/R18 */
static uint8_t level_reg(const struct adc_side *side, uint8_t input)
{
	switch (input) {
	case TLV320AIC3104_INPUT_LINE1:
		return side->line1_reg;
	case TLV320AIC3104_INPUT_MIC1L:
		return side->mic1l_reg;
	case TLV320AIC3106_INPUT_LINE2:
		return side->aic3106_line2_reg;
	default:
		return 0U;
	}
}

static int disconnect_other_inputs(const struct device *dev, const struct adc_side *side,
				   uint8_t input)
{
	const uint8_t regs[] = {
		side->line1_reg,
		/* 0 on the left ADC, where MIC1L is the LINE1 connection */
		(side->mic1l_reg != side->line1_reg) ? side->mic1l_reg : 0U,
		input_is_supported(dev, TLV320AIC3106_INPUT_LINE2) ? side->aic3106_line2_reg : 0U,
	};
	const uint8_t keep = level_reg(side, input);
	int ret;

	for (size_t i = 0; i < ARRAY_SIZE(regs); i++) {
		if ((regs[i] == 0U) || (regs[i] == keep)) {
			continue;
		}
		ret = set_level_field(dev, regs[i], ADC_LEVEL_DISCONNECT);
		if (ret < 0) {
			return ret;
		}
	}
	if (input != TLV320AIC3104_INPUT_LINE2) {
		return tlv320aic3104_bus_write_reg(dev, 0, side->line2_reg,
						   LINE2_TO_ADC_DISCONNECT);
	}

	return 0;
}

static int write_input_level(const struct device *dev, const struct adc_side *side, uint8_t input)
{
	const struct tlv320aic3104_data *data = dev->data;
	const uint8_t atten = data->adc[side->adc].atten;
	const bool is_mono = (data->channel_mode == TLV320AIC3104_CHANNEL_MONO);

	if (input == TLV320AIC3104_INPUT_LINE2) {
		return tlv320aic3104_bus_write_reg(dev, 0, side->line2_reg,
						   line2_adc_val(side, atten, is_mono));
	}

	return set_level_field(dev, level_reg(side, input), atten);
}

static int connect_input(const struct device *dev, const struct adc_side *side, uint8_t input)
{
	/* Disconnect the old input first, so a failed write never leaves two summed */
	const int ret = disconnect_other_inputs(dev, side, input);

	if (ret < 0) {
		return ret;
	}

	return write_input_level(dev, side, input);
}

static int switch_input(const struct device *dev, const struct adc_side *side, uint8_t input)
{
	struct tlv320aic3104_data *data = dev->data;
	struct tlv320aic3104_adc_state *adc = &data->adc[side->adc];
	const int ret = connect_input(dev, side, input);

	if (ret < 0) {
		const int restore_ret = connect_input(dev, side, adc->input);

		if (restore_ret < 0) {
			LOG_WRN("Failed to reconnect the input after a failed switch: %d",
				restore_ret);
		}
		return ret;
	}
	adc->input = input;

	return 0;
}

static int connect_selected_inputs(const struct device *dev)
{
	const struct tlv320aic3104_data *data = dev->data;
	int ret;

	ret = connect_input(dev, &k_adc_left, data->adc[TLV320AIC3104_ADC_LEFT].input);
	if (ret < 0) {
		return ret;
	}

	return connect_input(dev, &k_adc_right, data->adc[TLV320AIC3104_ADC_RIGHT].input);
}

int tlv320aic3104_in_route_input(const struct device *dev, audio_channel_t channel, uint32_t input)
{
	bool do_left;
	bool do_right;
	int ret;

	if (!input_is_supported(dev, input)) {
		return -ENOTSUP;
	}

	ret = tlv320aic3104_channel_to_lr(channel, &do_left, &do_right);
	if (ret < 0) {
		return ret;
	}

	if (do_left) {
		ret = switch_input(dev, &k_adc_left, (uint8_t)input);
		if (ret < 0) {
			return ret;
		}
	}
	if (do_right) {
		ret = switch_input(dev, &k_adc_right, (uint8_t)input);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

/* Input gain in units of 0.1 dB: the PGA adds 0.5 dB steps on top of -1.5 dB input level steps */
#define ADC_PGA_STEP_DIDB     5
#define ADC_LEVEL_STEP_DIDB   15
#define ADC_PGA_GAIN_MAX_DIDB ((int)ADC_PGA_GAIN_MAX_CODE * ADC_PGA_STEP_DIDB)
#define ADC_GAIN_MIN_DIDB     (-(int)ADC_LEVEL_MAX_CODE * ADC_LEVEL_STEP_DIDB)

static int write_pga(const struct device *dev, const struct adc_side *side)
{
	const struct tlv320aic3104_data *data = dev->data;

	return tlv320aic3104_bus_write_reg(dev, 0, side->pga_reg, data->adc[side->adc].pga);
}

static bool agc_is_on(const struct tlv320aic3104_adc_state *adc)
{
	return (adc->agc.ctrl_a & AGC_ENABLE) != 0U;
}

/* While the AGC runs, the volume waits in the driver state until it is switched off */
static int write_pga_volume(const struct device *dev, const struct adc_side *side)
{
	const struct tlv320aic3104_data *data = dev->data;

	return agc_is_on(&data->adc[side->adc]) ? 0 : write_pga(dev, side);
}

static int set_side_volume(const struct device *dev, const struct adc_side *side, int gain_didb)
{
	struct tlv320aic3104_data *data = dev->data;
	struct tlv320aic3104_adc_state *adc = &data->adc[side->adc];
	const int above_min =
		CLAMP(gain_didb, ADC_GAIN_MIN_DIDB, ADC_PGA_GAIN_MAX_DIDB) - ADC_GAIN_MIN_DIDB;
	/* Counted from the minimum, so a gain below 0 dB is rounded down as well */
	const int gain = (above_min / ADC_PGA_STEP_DIDB) * ADC_PGA_STEP_DIDB + ADC_GAIN_MIN_DIDB;
	const uint8_t old_atten = adc->atten;
	int ret;

	adc->atten = (uint8_t)DIV_ROUND_UP(MAX(-gain, 0), ADC_LEVEL_STEP_DIDB);
	adc->pga = (uint8_t)((gain + (adc->atten * ADC_LEVEL_STEP_DIDB)) / ADC_PGA_STEP_DIDB);

	/* The state between the two writes is the quieter one */
	if (adc->atten > old_atten) {
		ret = write_input_level(dev, side, adc->input);
		if (ret < 0) {
			return ret;
		}
		return write_pga_volume(dev, side);
	}

	ret = write_pga_volume(dev, side);
	if (ret < 0) {
		return ret;
	}
	return write_input_level(dev, side, adc->input);
}

int tlv320aic3104_in_set_volume(const struct device *dev, audio_channel_t channel, int gain_didb)
{
	bool do_left;
	bool do_right;
	int ret;

	ret = tlv320aic3104_channel_to_lr(channel, &do_left, &do_right);
	if (ret < 0) {
		return ret;
	}

	if (do_left) {
		ret = set_side_volume(dev, &k_adc_left, gain_didb);
		if (ret < 0) {
			return ret;
		}
	}
	if (do_right) {
		ret = set_side_volume(dev, &k_adc_right, gain_didb);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

#define AGC_TIME_CODE_COUNT      4U
#define AGC_NOISE_MAX_DB         (-30)
#define AGC_NOISE_MIN_DB         (-90)
#define AGC_NOISE_STEP_DB        2
#define AGC_HYSTERESIS_MAX_DB    3U
#define AGC_HYSTERESIS_OFF       3U
#define AGC_NOISE_DEBOUNCE_MAX   31U
#define AGC_SIGNAL_DEBOUNCE_MAX  7U
#define AGC_DEBOUNCE_LINEAR_CODE 8U
#define AGC_DEBOUNCE_LINEAR_US   64000U
#define AGC_GAIN_STEP_DIDB       5

static int agc_time_code(const uint16_t *times, uint16_t time_ms)
{
	for (size_t i = 0; i < AGC_TIME_CODE_COUNT; i++) {
		if (times[i] == time_ms) {
			return (int)i;
		}
	}

	return -EINVAL;
}

/* 0, then 0.5 ms doubled per code up to 32 ms, then multiples of 64 ms */
static int agc_debounce_code(uint32_t debounce_us, uint8_t max_code)
{
	for (uint8_t code = 0; code <= max_code; code++) {
		uint32_t us = 0U;

		if (code >= AGC_DEBOUNCE_LINEAR_CODE) {
			us = (code - AGC_DEBOUNCE_LINEAR_CODE + 1U) * AGC_DEBOUNCE_LINEAR_US;
		} else if (code > 0U) {
			us = 500U << (code - 1U);
		} else {
			/* No debounce */
		}
		if (us == debounce_us) {
			return code;
		}
	}

	return -EINVAL;
}

static int agc_noise_code(int threshold_db)
{
	if (threshold_db == 0) {
		return 0;
	}
	if (!IN_RANGE(threshold_db, AGC_NOISE_MIN_DB, AGC_NOISE_MAX_DB) ||
	    ((threshold_db % AGC_NOISE_STEP_DB) != 0)) {
		return -EINVAL;
	}

	return ((AGC_NOISE_MAX_DB - threshold_db) / AGC_NOISE_STEP_DB) + 1;
}

static int agc_target_code(int target_didb)
{
	static const int16_t targets[] = {-55, -80, -100, -120, -140, -170, -200, -240};

	for (size_t i = 0; i < ARRAY_SIZE(targets); i++) {
		if (targets[i] == target_didb) {
			return (int)i;
		}
	}

	return -EINVAL;
}

static int agc_to_regs(const struct tlv320aic3104_agc *agc, struct tlv320aic3104_agc_regs *regs)
{
	static const uint16_t attack_ms[AGC_TIME_CODE_COUNT] = {8, 11, 16, 20};
	static const uint16_t decay_ms[AGC_TIME_CODE_COUNT] = {100, 200, 400, 500};
	const int target = agc_target_code(agc->target_level);
	const int attack = agc_time_code(attack_ms, agc->attack_ms);
	const int decay = agc_time_code(decay_ms, agc->decay_ms);
	const int noise = agc_noise_code(agc->noise_threshold);
	const int noise_debounce =
		agc_debounce_code(agc->noise_debounce_us, AGC_NOISE_DEBOUNCE_MAX);
	const int signal_debounce =
		agc_debounce_code(agc->signal_debounce_us, AGC_SIGNAL_DEBOUNCE_MAX);
	const uint8_t hysteresis =
		(agc->noise_hysteresis == 0U) ? AGC_HYSTERESIS_OFF : agc->noise_hysteresis - 1U;

	if (!agc->enable) {
		*regs = (struct tlv320aic3104_agc_regs){0};
		return 0;
	}
	if ((target < 0) || (attack < 0) || (decay < 0) || (noise < 0) || (noise_debounce < 0) ||
	    (signal_debounce < 0) || (agc->noise_hysteresis > AGC_HYSTERESIS_MAX_DB) ||
	    (agc->max_gain > ADC_PGA_GAIN_MAX_DIDB) || ((agc->max_gain % ADC_PGA_STEP_DIDB) != 0)) {
		return -EINVAL;
	}

	regs->ctrl_a = (uint8_t)(AGC_ENABLE | (target << AGC_TARGET_SHIFT) |
				 (attack << AGC_ATTACK_SHIFT) | decay);
	regs->ctrl_b = (uint8_t)((agc->max_gain / ADC_PGA_STEP_DIDB) << AGC_MAX_GAIN_SHIFT);
	regs->ctrl_c = (uint8_t)((hysteresis << AGC_HYSTERESIS_SHIFT) | (noise << AGC_NOISE_SHIFT));
	regs->debounce = (uint8_t)((noise_debounce << AGC_NOISE_DEBOUNCE_SHIFT) | signal_debounce);

	return 0;
}

/* The AGC must be off. The enable bit goes last, so it never runs on half a setting. */
static int write_agc(const struct device *dev, const struct adc_side *side,
		     const struct tlv320aic3104_agc_regs *agc)
{
	int ret;

	ret = tlv320aic3104_bus_write_reg(dev, 0, side->agc_reg + 1U, agc->ctrl_b);
	if (ret < 0) {
		return ret;
	}
	ret = tlv320aic3104_bus_write_reg(dev, 0, side->agc_reg + 2U, agc->ctrl_c);
	if (ret < 0) {
		return ret;
	}
	ret = tlv320aic3104_bus_write_reg(dev, 0, side->agc_debounce_reg, agc->debounce);
	if (ret < 0) {
		return ret;
	}

	return tlv320aic3104_bus_write_reg(dev, 0, side->agc_reg, agc->ctrl_a);
}

/* For a codec after reset, which has the AGC off */
int tlv320aic3104_in_write_agc(const struct device *dev)
{
	const struct tlv320aic3104_data *data = dev->data;
	int ret;

	if (agc_is_on(&data->adc[TLV320AIC3104_ADC_LEFT])) {
		ret = write_agc(dev, &k_adc_left, &data->adc[TLV320AIC3104_ADC_LEFT].agc);
		if (ret < 0) {
			return ret;
		}
	}
	if (agc_is_on(&data->adc[TLV320AIC3104_ADC_RIGHT])) {
		return write_agc(dev, &k_adc_right, &data->adc[TLV320AIC3104_ADC_RIGHT].agc);
	}

	return 0;
}

/* The datasheet does not say which PGA gain the AGC leaves behind, so the volume is written again
 */
static int switch_agc_off(const struct device *dev, const struct adc_side *side)
{
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	ret = tlv320aic3104_bus_write_reg(dev, 0, side->agc_reg, 0U);
	if (ret < 0) {
		return ret;
	}
	data->adc[side->adc].agc.ctrl_a = 0U;

	return write_pga(dev, side);
}

static int set_side_agc(const struct device *dev, const struct adc_side *side,
			const struct tlv320aic3104_agc_regs *agc)
{
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	if ((agc->ctrl_a & AGC_ENABLE) == 0U) {
		return switch_agc_off(dev, side);
	}

	ret = tlv320aic3104_bus_write_reg(dev, 0, side->agc_reg, 0U);
	if (ret == 0) {
		data->adc[side->adc].agc.ctrl_a = 0U;
		ret = write_agc(dev, side, agc);
	}
	if (ret == 0) {
		data->adc[side->adc].agc = *agc;
	} else {
		const int off_ret = switch_agc_off(dev, side);

		if (off_ret < 0) {
			LOG_WRN("Failed to switch the AGC off after a failed setup: %d", off_ret);
		}
	}

	return ret;
}

static int agc_set_locked(const struct device *dev, audio_channel_t channel,
			  const struct tlv320aic3104_agc *agc)
{
	struct tlv320aic3104_agc_regs regs;
	bool do_left;
	bool do_right;
	int ret;

	if (agc == NULL) {
		return -EINVAL;
	}
	ret = tlv320aic3104_channel_to_lr(channel, &do_left, &do_right);
	if (ret < 0) {
		return ret;
	}
	ret = agc_to_regs(agc, &regs);
	if (ret < 0) {
		return ret;
	}

	if (do_left) {
		ret = set_side_agc(dev, &k_adc_left, &regs);
		if (ret < 0) {
			return ret;
		}
	}
	if (do_right) {
		ret = set_side_agc(dev, &k_adc_right, &regs);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

static int agc_gain_get_locked(const struct device *dev, audio_channel_t channel, int *gain)
{
	const struct tlv320aic3104_data *data = dev->data;
	const struct adc_side *side;
	bool do_left;
	bool do_right;
	uint8_t val;
	int ret;

	if (gain == NULL) {
		return -EINVAL;
	}
	ret = tlv320aic3104_channel_to_lr(channel, &do_left, &do_right);
	if (ret < 0) {
		return ret;
	}
	if (do_left && do_right) {
		return -EINVAL;
	}

	side = do_left ? &k_adc_left : &k_adc_right;
	if (!agc_is_on(&data->adc[side->adc]) || !data->input_running) {
		return -ENODATA;
	}
	ret = tlv320aic3104_bus_read_reg(dev, 0, side->agc_gain_reg, &val);
	if (ret < 0) {
		return ret;
	}
	*gain = (int8_t)val * AGC_GAIN_STEP_DIDB;

	return 0;
}

#define MIC_BIAS_LEVEL_2V   1U
#define MIC_BIAS_LEVEL_2V5  2U
#define MIC_BIAS_LEVEL_AVDD 3U

static uint8_t micbias_reg_value(uint8_t level)
{
	switch (level) {
	case MIC_BIAS_LEVEL_2V:
		return MICBIAS_2V;
	case MIC_BIAS_LEVEL_2V5:
		return MICBIAS_2V5;
	case MIC_BIAS_LEVEL_AVDD:
		return MICBIAS_AVDD;
	default:
		return MICBIAS_OFF;
	}
}

static uint8_t adc_hpf_reg_value(uint8_t code)
{
	const uint8_t corner = (uint8_t)(code & ADC_HPF_CORNER_MASK);

	return (uint8_t)((corner << ADC_HPF_LEFT_SHIFT) | (corner << ADC_HPF_RIGHT_SHIFT));
}

static int power_up_inputs(const struct device *dev)
{
	const struct tlv320aic3104_config *cfg = dev->config;
	int ret;

	/* A failed switch can have left an input disconnected */
	ret = connect_selected_inputs(dev);
	if (ret < 0) {
		return ret;
	}

	ret = set_adc_power(dev, LINE1L_TO_LADC_CTRL, true);
	if (ret < 0) {
		return ret;
	}
	ret = set_adc_power(dev, LINE1R_TO_RADC_CTRL, true);
	if (ret < 0) {
		return ret;
	}

	ret = tlv320aic3104_bus_write_reg(dev, 0, MICBIAS_CTRL,
					  micbias_reg_value(cfg->mic_bias_level));
	if (ret < 0) {
		return ret;
	}
	ret = tlv320aic3104_bus_write_reg(dev, 0, CODEC_FILTER, adc_hpf_reg_value(cfg->adc_hpf));
	if (ret < 0) {
		return ret;
	}

	ret = write_pga(dev, &k_adc_left);
	if (ret < 0) {
		return ret;
	}
	return write_pga(dev, &k_adc_right);
}

int tlv320aic3104_in_start(const struct device *dev)
{
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	if (!data->inputs_configured) {
		LOG_ERR("Capture is not configured");
		return -ENOTSUP;
	}

	ret = power_up_inputs(dev);
	if (ret < 0) {
		if (!data->input_running) {
			int stop_ret = tlv320aic3104_in_stop(dev);

			if (stop_ret < 0) {
				LOG_WRN("Failed to power down inputs after a failed start: %d",
					stop_ret);
			}
		}
		return ret;
	}
	data->input_running = true;

	return 0;
}

int tlv320aic3104_in_stop(const struct device *dev)
{
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	/* Attempt every write, so one failure does not leave the rest of the path on */
	ret = tlv320aic3104_bus_write_reg(dev, 0, LEFT_ADC_PGA_GAIN, ADC_PGA_MUTE);
	ret = first_error(ret,
			  tlv320aic3104_bus_write_reg(dev, 0, RIGHT_ADC_PGA_GAIN, ADC_PGA_MUTE));
	ret = first_error(ret, set_adc_power(dev, LINE1L_TO_LADC_CTRL, false));
	ret = first_error(ret, set_adc_power(dev, LINE1R_TO_RADC_CTRL, false));
	ret = first_error(ret, tlv320aic3104_bus_write_reg(dev, 0, MICBIAS_CTRL, MICBIAS_OFF));
	if (ret < 0) {
		return ret;
	}
	data->input_running = false;

	return 0;
}

/*
 * Output path
 */

static int write_output_volume_regs(const struct device *dev, uint8_t dac_vol, uint8_t routing_vol);

static uint8_t left_mixer_reg(uint8_t output)
{
	return (output == TLV320AIC3104_OUTPUT_LOP) ? DAC_L1_TO_LEFT_LOP_VOL : DAC_L1_TO_HPLOUT_VOL;
}

static uint8_t right_mixer_reg(uint8_t output)
{
	return (output == TLV320AIC3104_OUTPUT_LOP) ? DAC_R1_TO_RIGHT_LOP_VOL
						    : DAC_R1_TO_HPROUT_VOL;
}

int tlv320aic3104_out_init_hprcom(const struct device *dev)
{
	const struct tlv320aic3104_config *cfg = dev->config;
	int ret;

	if (!cfg->hprcom_vcm_output) {
		return 0;
	}

	ret = tlv320aic3104_bus_update_reg(dev, 0, HP_OUTPUT_DRIVER_CTRL,
					   HP_OUTPUT_DRIVER_HPRCOM_MODE_MASK,
					   HP_OUTPUT_DRIVER_HPRCOM_MODE_VCM);
	if (ret < 0) {
		return ret;
	}

	return tlv320aic3104_bus_write_reg(dev, 0, HPRCOM_LEVEL, HPRCOM_LEVEL_0DB_UNMUTED_POWERED);
}

static uint8_t output_routing_vol(const struct tlv320aic3104_data *data)
{
	return data->output_muted ? DAC_TO_OUT_ROUTED_MUTE : data->last_routing_vol;
}

static int write_output_gain(const struct device *dev)
{
	const struct tlv320aic3104_data *data = dev->data;
	const uint8_t gain = (uint8_t)(data->last_output_gain << OUTPUT_LEVEL_GAIN_SHIFT);
	int ret;

	ret = tlv320aic3104_bus_write_reg(dev, 0, HPLOUT_LEVEL,
					  HP_LEVEL_0DB_UNMUTED_POWERED | gain);
	ret = first_error(ret, tlv320aic3104_bus_write_reg(dev, 0, HPROUT_LEVEL,
							   HP_LEVEL_0DB_UNMUTED_POWERED | gain));
	ret = first_error(ret, tlv320aic3104_bus_write_reg(dev, 0, LEFT_LOP_LEVEL,
							   LOP_LEVEL_0DB_UNMUTED_POWERED | gain));

	return first_error(ret, tlv320aic3104_bus_write_reg(dev, 0, RIGHT_LOP_LEVEL,
							    LOP_LEVEL_0DB_UNMUTED_POWERED | gain));
}

static int write_output_level(const struct device *dev)
{
	const struct tlv320aic3104_data *data = dev->data;
	int ret;

	if (data->output_muted) {
		return write_output_volume_regs(dev, DAC_VOL_MUTE, DAC_TO_OUT_ROUTED_MUTE);
	}

	/* Before the DAC and the mixer, so the gain settles while the output is still muted */
	ret = write_output_gain(dev);

	return first_error(
		ret, write_output_volume_regs(dev, data->last_dac_vol, data->last_routing_vol));
}

int tlv320aic3104_out_start(const struct device *dev)
{
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	if (!data->outputs_powered) {
		LOG_ERR("Playback is not configured");
		return -ENOTSUP;
	}

	ret = tlv320aic3104_fault_check(dev);
	if (ret < 0) {
		return ret;
	}

	ret = write_output_level(dev);
	if (ret < 0) {
		if (!data->output_running) {
			int mute_ret =
				write_output_volume_regs(dev, DAC_VOL_MUTE, DAC_TO_OUT_ROUTED_MUTE);

			if (mute_ret < 0) {
				LOG_WRN("Failed to mute output after a failed start: %d", mute_ret);
			}
		}
		return ret;
	}
	data->output_running = true;

	return 0;
}

int tlv320aic3104_out_stop(const struct device *dev)
{
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	ret = write_output_volume_regs(dev, DAC_VOL_MUTE, DAC_TO_OUT_ROUTED_MUTE);
	if (ret < 0) {
		return ret;
	}
	data->output_running = false;

	return 0;
}

static int write_output_volume_regs(const struct device *dev, uint8_t dac_vol, uint8_t routing_vol)
{
	const struct tlv320aic3104_data *data = dev->data;
	int ret;

	/* Attempt every write, so one failure does not leave the other channel playing */
	ret = tlv320aic3104_bus_write_reg(dev, 0, LEFT_DAC_VOL, dac_vol);
	ret = first_error(ret, tlv320aic3104_bus_write_reg(dev, 0, RIGHT_DAC_VOL, dac_vol));
	ret = first_error(ret, tlv320aic3104_bus_write_reg(
				       dev, 0, left_mixer_reg(data->output_left), routing_vol));
	return first_error(ret, tlv320aic3104_bus_write_reg(
					dev, 0, right_mixer_reg(data->output_right), routing_vol));
}

int tlv320aic3104_out_set_volume(const struct device *dev, int vol)
{
	struct tlv320aic3104_data *data = dev->data;
	uint8_t atten;

	if (!IN_RANGE(vol, -CODEC_VOLUME_ATTEN_MAX, CODEC_VOLUME_GAIN_MAX)) {
		return -EINVAL;
	}

	atten = (uint8_t)MAX(-vol, 0);
	data->last_dac_vol = atten;
	data->last_routing_vol = DAC_TO_OUT_ROUTED_0DB | atten;
	data->last_output_gain = (uint8_t)MAX(vol, 0);

	/* When muted this mutes again, so an earlier mute that failed cannot stay unnoticed */
	if (!data->output_running) {
		return 0;
	}

	return write_output_level(dev);
}

int tlv320aic3104_out_set_mute(const struct device *dev, bool mute)
{
	struct tlv320aic3104_data *data = dev->data;
	const bool was_muted = data->output_muted;
	int ret;

	data->output_muted = mute;

	if (!data->output_running) {
		return 0;
	}

	ret = write_output_level(dev);
	if ((ret < 0) && was_muted && !mute) {
		int mute_ret;

		/* A later volume change or start must not finish an unmute that failed */
		data->output_muted = true;
		mute_ret = write_output_level(dev);
		if (mute_ret < 0) {
			LOG_WRN("Failed to mute output after a failed unmute: %d", mute_ret);
		}
	}

	return ret;
}

static int set_route_bit(const struct device *dev, uint8_t addr, bool routed)
{
	return tlv320aic3104_bus_update_reg(dev, 0, addr, DAC_TO_OUT_ROUTE_BIT,
					    routed ? DAC_TO_OUT_ROUTE_BIT : 0);
}

static int select_terminal(const struct device *dev, uint8_t current, uint8_t selected,
			   uint8_t other)
{
	const struct tlv320aic3104_data *data = dev->data;
	const uint8_t vol =
		data->output_running ? output_routing_vol(data) : DAC_TO_OUT_ROUTED_MUTE;
	int ret = set_route_bit(dev, other, false);

	if (ret < 0) {
		return ret;
	}

	ret = tlv320aic3104_bus_write_reg(dev, 0, selected, vol);
	if ((ret < 0) && (current == other)) {
		const int restore_ret = tlv320aic3104_bus_write_reg(dev, 0, other, vol);

		if (restore_ret < 0) {
			LOG_WRN("Failed to reconnect the output after a failed switch: %d",
				restore_ret);
		}
	}

	return ret;
}

int tlv320aic3104_out_route_output(const struct device *dev, audio_channel_t channel,
				   uint32_t output)
{
	struct tlv320aic3104_data *data = dev->data;
	uint8_t selected_left;
	uint8_t other_left;
	uint8_t selected_right;
	uint8_t other_right;
	bool do_left;
	bool do_right;
	int ret;

	switch (output) {
	case TLV320AIC3104_OUTPUT_HP:
		selected_left = DAC_L1_TO_HPLOUT_VOL;
		other_left = DAC_L1_TO_LEFT_LOP_VOL;
		selected_right = DAC_R1_TO_HPROUT_VOL;
		other_right = DAC_R1_TO_RIGHT_LOP_VOL;
		break;
	case TLV320AIC3104_OUTPUT_LOP:
		selected_left = DAC_L1_TO_LEFT_LOP_VOL;
		other_left = DAC_L1_TO_HPLOUT_VOL;
		selected_right = DAC_R1_TO_RIGHT_LOP_VOL;
		other_right = DAC_R1_TO_HPROUT_VOL;
		break;
	default:
		return -ENOTSUP;
	}

	ret = tlv320aic3104_channel_to_lr(channel, &do_left, &do_right);
	if (ret < 0) {
		return ret;
	}

	if (do_left) {
		ret = select_terminal(dev, left_mixer_reg(data->output_left), selected_left,
				      other_left);
		if (ret < 0) {
			return ret;
		}
		data->output_left = (uint8_t)output;
	}
	if (do_right) {
		ret = select_terminal(dev, right_mixer_reg(data->output_right), selected_right,
				      other_right);
		if (ret < 0) {
			return ret;
		}
		data->output_right = (uint8_t)output;
	}

	return 0;
}

int tlv320aic3104_out_set_channel_mode(const struct device *dev, bool is_mono)
{
	return tlv320aic3104_bus_update_reg(
		dev, 0, CODEC_DATAPATH_SETUP, CODEC_DATAPATH_MODE_FIELD_MASK,
		is_mono ? CODEC_DATAPATH_DAC_MONO : CODEC_DATAPATH_DAC_STEREO);
}

/*
 * Top-level codec driver
 */

/* SLAS510G 10.3.1 asks for 10 ns or more; the margin covers a capacitor on RESET */
#define CODEC_RESET_PULSE_US  100U
/* Chosen margin: SLAS510G states no wait after a hardware or software reset */
#define CODEC_RESET_SETTLE_MS 1
#define PAGE_CACHE_UNKNOWN    0xFFU

/* A regulator driver need not wait until its output has settled */
#define CODEC_SUPPLY_SETTLE_MS 5

static int codec_pm_action(const struct device *dev, enum pm_device_action action);
static bool has_supplies(const struct tlv320aic3104_config *cfg);
static int codec_hw_reset(const struct device *dev);
static int codec_soft_reset(const struct device *dev);
static int write_channel_mode_regs(const struct device *dev, enum tlv320aic3104_channel_mode mode);
static int apply_clock_solution(const struct device *dev,
				const struct tlv320aic3104_clock_solution *sol);

struct init_reg {
	uint8_t addr;
	uint8_t val;
};

static const struct init_reg k_common_init_regs[] = {
	{ASI_CTRL_C, 0x00U},
	{CODEC_FILTER, 0x00U},
};

static const struct init_reg k_output_init_regs[] = {
	{DAC_POWER_DRV, DAC_POWER_ON},
	{OUTPUT_POP_REDUCTION, OUTPUT_POP_800MS_BG},
	{LEFT_DAC_VOL, DAC_VOL_MUTE},
	{RIGHT_DAC_VOL, DAC_VOL_MUTE},
	{DAC_L1_TO_HPLOUT_VOL, DAC_TO_OUT_ROUTED_MUTE},
	{HPLOUT_LEVEL, HP_LEVEL_0DB_UNMUTED_POWERED},
	{DAC_R1_TO_HPROUT_VOL, DAC_TO_OUT_ROUTED_MUTE},
	{HPROUT_LEVEL, HP_LEVEL_0DB_UNMUTED_POWERED},
	{DAC_L1_TO_LEFT_LOP_VOL, DAC_TO_OUT_ROUTED_MUTE},
	{LEFT_LOP_LEVEL, LOP_LEVEL_0DB_UNMUTED_POWERED},
	{DAC_R1_TO_RIGHT_LOP_VOL, DAC_TO_OUT_ROUTED_MUTE},
	{RIGHT_LOP_LEVEL, LOP_LEVEL_0DB_UNMUTED_POWERED},
	{DAC_QUIESCENT, 0x00U},
};

static int codec_initialize(const struct device *dev)
{
	const struct tlv320aic3104_config *cfg = dev->config;
	struct tlv320aic3104_data *data = dev->data;

	if (!tlv320aic3104_bus_is_ready(dev)) {
		LOG_ERR("I2C bus not ready");
		return -ENODEV;
	}

	if ((cfg->reset_gpio.port != NULL) && !gpio_is_ready_dt(&cfg->reset_gpio)) {
		LOG_ERR("Reset GPIO not ready");
		return -ENODEV;
	}

	for (size_t i = 0; i < ARRAY_SIZE(cfg->supplies); i++) {
		if ((cfg->supplies[i] != NULL) && !device_is_ready(cfg->supplies[i])) {
			LOG_ERR("Regulator %s not ready", cfg->supplies[i]->name);
			return -ENODEV;
		}
	}

	(void)k_mutex_init(&data->lock);
	data->powered = !has_supplies(cfg);

	data->page_cache = PAGE_CACHE_UNKNOWN;
	data->adc[TLV320AIC3104_ADC_LEFT].input = cfg->input_left;
	data->adc[TLV320AIC3104_ADC_RIGHT].input = cfg->input_right;
	data->adc[TLV320AIC3104_ADC_LEFT].pga = cfg->adc_pga;
	data->adc[TLV320AIC3104_ADC_RIGHT].pga = cfg->adc_pga;
	data->adc[TLV320AIC3104_ADC_LEFT].agc = cfg->agc;
	data->adc[TLV320AIC3104_ADC_RIGHT].agc = cfg->agc;
	data->last_dac_vol = DAC_VOL_0DB;
	data->last_routing_vol = DAC_TO_OUT_ROUTED_0DB;

	return pm_device_driver_init(dev, codec_pm_action);
}

static int write_init_regs(const struct device *dev, const struct init_reg *regs, size_t count)
{
	int ret;

	for (size_t i = 0; i < count; i++) {
		ret = tlv320aic3104_bus_write_reg(dev, 0, regs[i].addr, regs[i].val);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

static int route_to_paths(audio_route_t route, bool *playback, bool *capture)
{
	switch (route) {
	case AUDIO_ROUTE_PLAYBACK:
		*playback = true;
		*capture = false;
		return 0;
	case AUDIO_ROUTE_CAPTURE:
		*playback = false;
		*capture = true;
		return 0;
	case AUDIO_ROUTE_PLAYBACK_CAPTURE:
		*playback = true;
		*capture = true;
		return 0;
	case AUDIO_ROUTE_BYPASS:
	default:
		return -ENOTSUP;
	}
}

static int configure_outputs(const struct device *dev)
{
	const struct tlv320aic3104_config *cfg = dev->config;
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	ret = tlv320aic3104_bus_write_reg(dev, 0, HP_OUTPUT_STAGE,
					  (uint8_t)(cfg->output_cm << HP_OUTPUT_CM_SHIFT));
	if (ret < 0) {
		return ret;
	}
	ret = write_init_regs(dev, k_output_init_regs, ARRAY_SIZE(k_output_init_regs));
	if (ret < 0) {
		return ret;
	}
	ret = tlv320aic3104_out_init_hprcom(dev);
	if (ret < 0) {
		return ret;
	}

	ret = tlv320aic3104_out_route_output(dev, AUDIO_CHANNEL_FRONT_LEFT, data->output_left);
	if (ret < 0) {
		return ret;
	}

	ret = tlv320aic3104_out_route_output(dev, AUDIO_CHANNEL_FRONT_RIGHT, data->output_right);
	if (ret < 0) {
		return ret;
	}
	data->outputs_powered = true;

	return 0;
}

static int codec_mclk_rate(const struct device *dev, const struct audio_codec_cfg *cfg,
			   uint32_t *rate)
{
	const struct tlv320aic3104_config *dev_cfg = dev->config;
	int ret;

	if (dev_cfg->mclk_fixed_hz != 0U) {
		*rate = dev_cfg->mclk_fixed_hz;
		return 0;
	}

	if (dev_cfg->mclk_dev == NULL) {
		*rate = cfg->mclk_freq;
		return 0;
	}

	if (!device_is_ready(dev_cfg->mclk_dev)) {
		LOG_ERR("MCLK provider not ready");
		return -ENODEV;
	}

	ret = clock_control_get_rate(dev_cfg->mclk_dev, dev_cfg->mclk_subsys, rate);
	if (ret < 0) {
		LOG_ERR("Failed to read the MCLK rate: %d", ret);
	}

	return ret;
}

static int codec_mclk_on(const struct device *dev)
{
	const struct tlv320aic3104_config *dev_cfg = dev->config;
	int ret;

	if (dev_cfg->mclk_dev == NULL) {
		return 0;
	}

	ret = clock_control_on(dev_cfg->mclk_dev, dev_cfg->mclk_subsys);
	if ((ret < 0) && (ret != -EALREADY)) {
		LOG_ERR("Failed to switch on MCLK: %d", ret);
		return ret;
	}

	return 0;
}

static int codec_configure_locked(const struct device *dev, struct audio_codec_cfg *cfg)
{
	const struct tlv320aic3104_config *dev_cfg = dev->config;
	struct tlv320aic3104_data *data = dev->data;
	struct tlv320aic3104_clock_solution clock_sol;
	struct tlv320aic3104_dai_solution dai_sol;
	uint32_t mclk_hz;
	bool playback;
	bool capture;
	int ret;

	if (!data->powered) {
		return -ENODEV;
	}
	if (cfg == NULL) {
		return -EINVAL;
	}

	ret = route_to_paths(cfg->dai_route, &playback, &capture);
	if (ret < 0) {
		return ret;
	}

	ret = tlv320aic3104_dai_solve(cfg->dai_type, &cfg->dai_cfg.i2s, &dai_sol);
	if (ret < 0) {
		return ret;
	}

	ret = codec_mclk_rate(dev, cfg, &mclk_hz);
	if (ret < 0) {
		return ret;
	}

	ret = tlv320aic3104_clock_solve(mclk_hz, cfg->dai_cfg.i2s.frame_clk_freq, &clock_sol);
	if (ret < 0) {
		return ret;
	}

	/* Only a request that can be met switches the provider on */
	ret = codec_mclk_on(dev);
	if (ret < 0) {
		return ret;
	}

	if (data->supplies_settling) {
		/* RESET stays low until the supplies are stable */
		(void)k_msleep(CODEC_SUPPLY_SETTLE_MS);
		data->supplies_settling = false;
	}

	if (dev_cfg->reset_gpio.port != NULL) {
		ret = gpio_pin_configure_dt(&dev_cfg->reset_gpio, GPIO_OUTPUT_INACTIVE);
		if (ret < 0) {
			return ret;
		}
	}
	ret = codec_hw_reset(dev);
	if (ret < 0) {
		return ret;
	}
	ret = codec_soft_reset(dev);
	if (ret < 0) {
		return ret;
	}

	ret = write_channel_mode_regs(dev, data->channel_mode);
	if (ret < 0) {
		return ret;
	}

	ret = apply_clock_solution(dev, &clock_sol);
	if (ret < 0) {
		return ret;
	}

	ret = tlv320aic3104_bus_write_reg(dev, 0, ASI_CTRL_A, dai_sol.r8_asi_ctrl_a);
	if (ret < 0) {
		return ret;
	}
	ret = tlv320aic3104_bus_write_reg(dev, 0, ASI_CTRL_B, dai_sol.r9_asi_ctrl_b);
	if (ret < 0) {
		return ret;
	}
	ret = tlv320aic3104_bus_write_reg(dev, 0, HEADSET_DETECT_B,
					  dev_cfg->hprcom_vcm_output ? HEADSET_DETECT_B_PSEUDO_DIFF
								     : HEADSET_DETECT_B_AC_COUPLED);
	if (ret < 0) {
		return ret;
	}

	ret = write_init_regs(dev, k_common_init_regs, ARRAY_SIZE(k_common_init_regs));
	if (ret < 0) {
		return ret;
	}

	ret = connect_selected_inputs(dev);
	if (ret < 0) {
		return ret;
	}

	ret = tlv320aic3104_in_write_agc(dev);
	if (ret < 0) {
		return ret;
	}

	/* Enable the short-circuit protection before any headphone driver is powered */
	ret = tlv320aic3104_fault_init(dev);
	if (ret < 0) {
		return ret;
	}

	if (playback) {
		ret = configure_outputs(dev);
		if (ret < 0) {
			return ret;
		}
	}
	data->inputs_configured = capture;
	data->needs_configure = false;

	return 0;
}

static int codec_set_property_locked(const struct device *dev, audio_property_t property,
				     audio_channel_t channel, audio_property_value_t val)
{
	int ret;

	switch (property) {
	case AUDIO_PROPERTY_OUTPUT_VOLUME:
		if (channel != AUDIO_CHANNEL_ALL) {
			LOG_ERR("Only AUDIO_CHANNEL_ALL supported for output volume");
			return -EINVAL;
		}
		ret = tlv320aic3104_fault_check(dev);
		if (ret < 0) {
			return ret;
		}
		return tlv320aic3104_out_set_volume(dev, val.vol);
	case AUDIO_PROPERTY_OUTPUT_MUTE:
		if (channel != AUDIO_CHANNEL_ALL) {
			LOG_ERR("Only AUDIO_CHANNEL_ALL supported for output mute");
			return -EINVAL;
		}
		ret = tlv320aic3104_fault_check(dev);
		if (ret < 0) {
			return ret;
		}
		return tlv320aic3104_out_set_mute(dev, val.mute);
	case AUDIO_PROPERTY_INPUT_VOLUME:
		return tlv320aic3104_in_set_volume(dev, channel, val.vol);
	default:
		break;
	}

	return -EINVAL;
}

static int codec_start_locked(const struct device *dev, audio_dai_dir_t dir)
{
	const struct tlv320aic3104_data *data = dev->data;
	const bool input_was_running = data->input_running;
	int ret;

	if ((dir & AUDIO_DAI_DIR_RX) != 0U) {
		ret = tlv320aic3104_in_start(dev);
		if (ret < 0) {
			return ret;
		}
	}
	if ((dir & AUDIO_DAI_DIR_TX) != 0U) {
		ret = tlv320aic3104_out_start(dev);
		if (ret < 0) {
			if (((dir & AUDIO_DAI_DIR_RX) != 0U) && !input_was_running) {
				int stop_ret = tlv320aic3104_in_stop(dev);

				if (stop_ret < 0) {
					LOG_WRN("Failed to stop capture after a failed start: %d",
						stop_ret);
				}
			}
			return ret;
		}
	}

	return 0;
}

static int codec_stop_locked(const struct device *dev, audio_dai_dir_t dir)
{
	int ret = 0;
	int tx_ret;

	if ((dir & AUDIO_DAI_DIR_RX) != 0U) {
		ret = tlv320aic3104_in_stop(dev);
	}
	if ((dir & AUDIO_DAI_DIR_TX) != 0U) {
		tx_ret = tlv320aic3104_out_stop(dev);
		if (ret == 0) {
			ret = tx_ret;
		}
	}

	return ret;
}

static int codec_apply_properties(const struct device *dev)
{
	ARG_UNUSED(dev);

	return 0;
}

static void forget_running_paths(struct tlv320aic3104_data *data)
{
	data->input_running = false;
	data->inputs_configured = false;
	data->output_running = false;
	data->outputs_powered = false;
	data->fault_seen = 0U;
}

static int codec_hw_reset(const struct device *dev)
{
	const struct tlv320aic3104_config *cfg = dev->config;
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	if (cfg->reset_gpio.port == NULL) {
		data->page_cache = PAGE_CACHE_UNKNOWN;
		return 0;
	}

	ret = gpio_pin_set_dt(&cfg->reset_gpio, 1);
	if (ret < 0) {
		return ret;
	}
	data->page_cache = 0U;
	forget_running_paths(data);
	k_busy_wait(CODEC_RESET_PULSE_US);
	ret = gpio_pin_set_dt(&cfg->reset_gpio, 0);
	if (ret < 0) {
		return ret;
	}
	(void)k_msleep(CODEC_RESET_SETTLE_MS);

	return 0;
}

static int codec_soft_reset(const struct device *dev)
{
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	ret = tlv320aic3104_bus_write_reg(dev, 0, SOFT_RESET_ADDR, SOFT_RESET_ASSERT);
	if (ret < 0) {
		return ret;
	}
	forget_running_paths(data);
	(void)k_msleep(CODEC_RESET_SETTLE_MS);
	data->page_cache = 0U;

	return 0;
}

static int write_channel_mode_regs(const struct device *dev, enum tlv320aic3104_channel_mode mode)
{
	const bool is_mono = (mode == TLV320AIC3104_CHANNEL_MONO);
	int ret;

	ret = tlv320aic3104_out_set_channel_mode(dev, is_mono);

	return first_error(ret, tlv320aic3104_in_set_line2_routing(dev, is_mono));
}

static int switch_channel_mode(const struct device *dev, enum tlv320aic3104_channel_mode mode)
{
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	ret = write_channel_mode_regs(dev, mode);
	if (ret < 0) {
		/* A running stream must not be left with its channels in two modes */
		const int restore_ret = write_channel_mode_regs(dev, data->channel_mode);

		if (restore_ret < 0) {
			LOG_WRN("Failed to restore the channel mode after a failed switch: %d",
				restore_ret);
		}
		return ret;
	}
	data->channel_mode = (uint8_t)mode;

	return 0;
}

static int apply_clock_solution(const struct device *dev,
				const struct tlv320aic3104_clock_solution *sol)
{
	int ret;

	ret = tlv320aic3104_bus_write_reg(dev, 0, NDAC_NADC, sol->r2_ndac_nadc);
	if (ret < 0) {
		return ret;
	}
	ret = tlv320aic3104_bus_write_reg(dev, 0, PLL_PROG_A, sol->r3_pll_enable_q_p);
	if (ret < 0) {
		return ret;
	}
	ret = tlv320aic3104_bus_write_reg(dev, 0, PLL_PROG_B, sol->r4_pll_j);
	if (ret < 0) {
		return ret;
	}
	ret = tlv320aic3104_bus_write_reg(dev, 0, PLL_PROG_C, sol->r5_pll_d_msb);
	if (ret < 0) {
		return ret;
	}
	ret = tlv320aic3104_bus_write_reg(dev, 0, PLL_PROG_D, sol->r6_pll_d_lsb);
	if (ret < 0) {
		return ret;
	}
	ret = tlv320aic3104_bus_write_reg(dev, 0, PLL_PROG_E, sol->r11_pll_r);
	if (ret < 0) {
		return ret;
	}

	ret = tlv320aic3104_bus_write_reg(dev, 0, CODEC_CLKIN_SRC, sol->r101_codec_clkin_src);
	if (ret < 0) {
		return ret;
	}

	return tlv320aic3104_bus_update_reg(dev, 0, CODEC_DATAPATH_SETUP,
					    CODEC_DATAPATH_FSREF_FAMILY_BIT, sol->r7_fsref_family);
}

static int codec_route_output_locked(const struct device *dev, audio_channel_t channel,
				     uint32_t output)
{
	int ret;

	if ((channel != AUDIO_CHANNEL_ALL) && (channel != AUDIO_CHANNEL_FRONT_CENTER)) {
		return tlv320aic3104_out_route_output(dev, channel, output);
	}

	/* Switch the mode last, so a rejected or failed route leaves it unchanged */
	ret = tlv320aic3104_out_route_output(dev, AUDIO_CHANNEL_ALL, output);
	if (ret < 0) {
		return ret;
	}

	return switch_channel_mode(dev, (channel == AUDIO_CHANNEL_FRONT_CENTER)
						? TLV320AIC3104_CHANNEL_MONO
						: TLV320AIC3104_CHANNEL_STEREO);
}

static bool has_supplies(const struct tlv320aic3104_config *cfg)
{
	for (size_t i = 0; i < ARRAY_SIZE(cfg->supplies); i++) {
		if (cfg->supplies[i] != NULL) {
			return true;
		}
	}

	return false;
}

/* Every supply is held once, so the count of a shared regulator stays balanced */
static int supplies_off(const struct device *dev)
{
	const struct tlv320aic3104_config *cfg = dev->config;
	struct tlv320aic3104_data *data = dev->data;

	if (!IS_ENABLED(CONFIG_AUDIO_TLV320AIC3104_REGULATOR)) {
		return 0;
	}

	for (size_t i = ARRAY_SIZE(cfg->supplies); i > 0U; i--) {
		const uint8_t bit = (uint8_t)BIT(i - 1U);
		int ret;

		if ((data->supplies_on & bit) == 0U) {
			continue;
		}
		ret = regulator_disable(cfg->supplies[i - 1U]);
		if (ret < 0) {
			/* The supplies before this one must not go off first */
			return ret;
		}
		data->supplies_on &= (uint8_t)~bit;
	}

	return 0;
}

/* No sleep between the supplies: DVDD must follow AVDD within 5 ms (SLAS510G Table 12-1) */
static int supplies_on(const struct device *dev)
{
	const struct tlv320aic3104_config *cfg = dev->config;
	struct tlv320aic3104_data *data = dev->data;

	if (!IS_ENABLED(CONFIG_AUDIO_TLV320AIC3104_REGULATOR)) {
		return 0;
	}

	for (size_t i = 0; i < ARRAY_SIZE(cfg->supplies); i++) {
		const uint8_t bit = (uint8_t)BIT(i);
		int ret;

		if ((cfg->supplies[i] == NULL) || ((data->supplies_on & bit) != 0U)) {
			continue;
		}
		ret = regulator_enable(cfg->supplies[i]);
		if (ret < 0) {
			const int off_ret = supplies_off(dev);

			if (off_ret < 0) {
				LOG_ERR("Failed to switch the supplies off again: %d", off_ret);
			}
			return ret;
		}
		data->supplies_on |= bit;
	}
	data->supplies_settling = true;

	return 0;
}

static int assert_reset(const struct device *dev)
{
	const struct tlv320aic3104_config *cfg = dev->config;

	if (cfg->reset_gpio.port == NULL) {
		return 0;
	}

	return gpio_pin_configure_dt(&cfg->reset_gpio, GPIO_OUTPUT_ACTIVE);
}

static int codec_resume_locked(const struct device *dev)
{
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	ret = assert_reset(dev);
	if (ret < 0) {
		return ret;
	}
	data->needs_configure = true;
	ret = supplies_on(dev);
	data->powered = (ret == 0);

	return ret;
}

static int codec_suspend_locked(const struct device *dev)
{
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	if (data->input_running || data->output_running) {
		return -EBUSY;
	}

	ret = assert_reset(dev);
	if (ret < 0) {
		return ret;
	}
	data->needs_configure = true;

	ret = supplies_off(dev);
	if (ret < 0) {
		/* The device stays active, so a configure must be able to start it again */
		const int on_ret = supplies_on(dev);

		if (on_ret < 0) {
			LOG_ERR("Failed to switch the supplies on again: %d", on_ret);
		}
		data->powered = (on_ret == 0);
		return ret;
	}
	data->powered = false;

	return 0;
}

static int codec_pm_action(const struct device *dev, enum pm_device_action action)
{
	const struct tlv320aic3104_config *cfg = dev->config;
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
		if (!has_supplies(cfg)) {
			return 0;
		}
		(void)k_mutex_lock(&data->lock, K_FOREVER);
		ret = codec_resume_locked(dev);
		(void)k_mutex_unlock(&data->lock);
		return ret;
	case PM_DEVICE_ACTION_SUSPEND:
		if (!has_supplies(cfg)) {
			return -ENOTSUP;
		}
		/* The idle thread can suspend devices and must not wait */
		if (k_mutex_lock(&data->lock, K_NO_WAIT) < 0) {
			return -EBUSY;
		}
		ret = codec_suspend_locked(dev);
		(void)k_mutex_unlock(&data->lock);
		return ret;
	default:
		return -ENOTSUP;
	}
}

/* 0 when the codec can take a call other than configure */
static int check_ready(const struct device *dev)
{
	const struct tlv320aic3104_data *data = dev->data;

	return (data->powered && !data->needs_configure) ? 0 : -ENODEV;
}

static void codec_unlock(const struct device *dev)
{
	struct tlv320aic3104_data *data = dev->data;

	if (data->fault_cb_thread != NULL) {
		/* The thread that runs the callback also reports what this call has found */
		(void)k_mutex_unlock(&data->lock);
		return;
	}

	while (data->fault_notify && (data->fault_cb != NULL)) {
		const audio_codec_error_callback_t cb = data->fault_cb;
		const uint32_t errors = data->fault_sticky_errors;

		data->fault_notify = false;
		data->fault_cb_thread = k_current_get();
		(void)k_mutex_unlock(&data->lock);

		cb(dev, errors);

		(void)k_mutex_lock(&data->lock, K_FOREVER);
		data->fault_cb_thread = NULL;
	}
	data->fault_notify = false;
	(void)k_mutex_unlock(&data->lock);
}

static int codec_configure(const struct device *dev, struct audio_codec_cfg *cfg)
{
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	ret = codec_configure_locked(dev, cfg);
	codec_unlock(dev);

	return ret;
}

static int codec_set_property(const struct device *dev, audio_property_t property,
			      audio_channel_t channel, audio_property_value_t val)
{
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	ret = check_ready(dev);
	if (ret == 0) {
		ret = codec_set_property_locked(dev, property, channel, val);
	}
	codec_unlock(dev);

	return ret;
}

static int codec_start(const struct device *dev, audio_dai_dir_t dir)
{
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	ret = check_ready(dev);
	if (ret == 0) {
		ret = codec_start_locked(dev, dir);
	}
	codec_unlock(dev);

	return ret;
}

static int codec_stop(const struct device *dev, audio_dai_dir_t dir)
{
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	ret = check_ready(dev);
	if (ret == 0) {
		ret = codec_stop_locked(dev, dir);
	}
	codec_unlock(dev);

	return ret;
}

static int codec_route_input(const struct device *dev, audio_channel_t channel, uint32_t input)
{
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	ret = check_ready(dev);
	if (ret == 0) {
		ret = tlv320aic3104_in_route_input(dev, channel, input);
	}
	codec_unlock(dev);

	return ret;
}

static int codec_route_output(const struct device *dev, audio_channel_t channel, uint32_t output)
{
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	ret = check_ready(dev);
	if (ret == 0) {
		ret = codec_route_output_locked(dev, channel, output);
	}
	codec_unlock(dev);

	return ret;
}

static int codec_clear_errors(const struct device *dev)
{
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	ret = check_ready(dev);
	if (ret == 0) {
		ret = tlv320aic3104_fault_clear(dev);
	}
	codec_unlock(dev);

	return ret;
}

static int codec_register_error_callback(const struct device *dev, audio_codec_error_callback_t cb)
{
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	ret = tlv320aic3104_fault_register_callback(dev, cb);
	codec_unlock(dev);

	return ret;
}

int tlv320aic3104_agc_set(const struct device *dev, audio_channel_t channel,
			  const struct tlv320aic3104_agc *agc)
{
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	ret = check_ready(dev);
	if (ret == 0) {
		ret = agc_set_locked(dev, channel, agc);
	}
	codec_unlock(dev);

	return ret;
}

int tlv320aic3104_agc_gain_get(const struct device *dev, audio_channel_t channel, int *gain)
{
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	ret = check_ready(dev);
	if (ret == 0) {
		ret = agc_gain_get_locked(dev, channel, gain);
	}
	codec_unlock(dev);

	return ret;
}

static void codec_start_output(const struct device *dev)
{
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	ret = check_ready(dev);
	if (ret == 0) {
		ret = tlv320aic3104_out_start(dev);
	}
	codec_unlock(dev);

	if (ret < 0) {
		LOG_ERR("Failed to start output: %d", ret);
	}
}

static void codec_stop_output(const struct device *dev)
{
	struct tlv320aic3104_data *data = dev->data;
	int ret;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	ret = check_ready(dev);
	if (ret == 0) {
		ret = tlv320aic3104_out_stop(dev);
	}
	codec_unlock(dev);

	if (ret < 0) {
		LOG_ERR("Failed to stop output: %d", ret);
	}
}

static DEVICE_API(audio_codec, codec_driver_api) = {
	.configure = codec_configure,
	.start_output = codec_start_output,
	.stop_output = codec_stop_output,
	.set_property = codec_set_property,
	.apply_properties = codec_apply_properties,
	.route_input = codec_route_input,
	.route_output = codec_route_output,
	.start = codec_start,
	.stop = codec_stop,
	.clear_errors = codec_clear_errors,
	.register_error_callback = codec_register_error_callback,
};

#define TLV320AIC3104_MCLK_NODE(inst) DT_INST_CLOCKS_CTLR_BY_NAME(inst, mclk)

/* An SoC clock controller can have a clock-frequency that is not the rate of its MCLK output */
#define TLV320AIC3104_MCLK_IS_FIXED(inst)                                                          \
	COND_CODE_1(DT_INST_CLOCKS_HAS_NAME(inst, mclk),                                           \
		    (DT_NODE_HAS_COMPAT(TLV320AIC3104_MCLK_NODE(inst), fixed_clock)), (0))

#define TLV320AIC3104_MCLK_FIXED_HZ(inst)                                                          \
	COND_CODE_1(TLV320AIC3104_MCLK_IS_FIXED(inst),                                             \
		    (DT_PROP(TLV320AIC3104_MCLK_NODE(inst), clock_frequency)), (0U))

#define TLV320AIC3104_MCLK_DEV(inst)                                                               \
	COND_CODE_1(DT_INST_CLOCKS_HAS_NAME(inst, mclk),                                           \
		    (COND_CODE_1(TLV320AIC3104_MCLK_IS_FIXED(inst), (NULL),                        \
				 (DEVICE_DT_GET(TLV320AIC3104_MCLK_NODE(inst))))),                 \
		    (NULL))

#define TLV320AIC3104_MCLK_SUBSYS(inst)                                                            \
	((clock_control_subsys_t)(uintptr_t)DT_INST_PHA_BY_NAME_OR(inst, clocks, mclk, name, 0))

#define TLV320AIC3104_SUPPLY(inst, prop)                                                           \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, prop),                                             \
		    (DEVICE_DT_GET(DT_INST_PHANDLE(inst, prop))), (NULL))

/* The enums of the AGC properties list the values in the order of their codes */
#define TLV320AIC3104_AGC_CTRL_A(inst)                                                             \
	(DT_INST_PROP(inst, agc_enable)                                                            \
		 ? (AGC_ENABLE | (DT_INST_ENUM_IDX(inst, agc_target_level) << AGC_TARGET_SHIFT) |  \
		    (DT_INST_ENUM_IDX(inst, agc_attack_time_ms) << AGC_ATTACK_SHIFT) |             \
		    DT_INST_ENUM_IDX(inst, agc_decay_time_ms))                                     \
		 : 0U)

/* Threshold 0 is code 0, 30 to 90 dB are codes 1 to 31. Hysteresis 0 is code 3, 1 to 3 dB are
 * codes 0 to 2.
 */
#define TLV320AIC3104_AGC_NOISE_CODE(inst)                                                         \
	((DT_INST_PROP(inst, agc_noise_threshold) == 0)                                            \
		 ? 0                                                                               \
		 : (((DT_INST_PROP(inst, agc_noise_threshold) - 30) / 2) + 1))
#define TLV320AIC3104_AGC_CTRL_C(inst)                                                             \
	((((DT_INST_PROP(inst, agc_noise_hysteresis) + 3) % 4) << AGC_HYSTERESIS_SHIFT) |          \
	 (TLV320AIC3104_AGC_NOISE_CODE(inst) << AGC_NOISE_SHIFT))

#define TLV320AIC3104_AGC(inst)                                                                    \
	{                                                                                          \
		.ctrl_a = (uint8_t)TLV320AIC3104_AGC_CTRL_A(inst),                                 \
		.ctrl_b = (uint8_t)((DT_INST_PROP(inst, agc_max_gain) / ADC_PGA_STEP_DIDB)         \
				    << AGC_MAX_GAIN_SHIFT),                                        \
		.ctrl_c = (uint8_t)TLV320AIC3104_AGC_CTRL_C(inst),                                 \
		.debounce = (uint8_t)((DT_INST_ENUM_IDX(inst, agc_noise_debounce_us)               \
				       << AGC_NOISE_DEBOUNCE_SHIFT) |                              \
				      DT_INST_ENUM_IDX(inst, agc_signal_debounce_us)),             \
	}

#define TLV320AIC3104_IS_PGA_GAIN(didb)                                                            \
	(IN_RANGE(didb, 0, ADC_PGA_GAIN_MAX_DIDB) && (((didb) % ADC_PGA_STEP_DIDB) == 0))
#define TLV320AIC3104_IS_NOISE_THRESHOLD(db)                                                       \
	(((db) == 0) || (IN_RANGE(db, 30, 90) && (((db) % 2) == 0)))

/* The enum of the capture input properties lists the inputs in the order of their values */
#define TLV320AIC3104_DEFINE(inst, part)                                                           \
	BUILD_ASSERT(TLV320AIC3104_IS_PGA_GAIN(DT_INST_PROP(inst, adc_pga_gain)),                  \
		     "adc-pga-gain must be 0 to 595 in steps of 5");                               \
	BUILD_ASSERT(TLV320AIC3104_IS_PGA_GAIN(DT_INST_PROP(inst, agc_max_gain)),                  \
		     "agc-max-gain must be 0 to 595 in steps of 5");                               \
	BUILD_ASSERT(TLV320AIC3104_IS_NOISE_THRESHOLD(DT_INST_PROP(inst, agc_noise_threshold)),    \
		     "agc-noise-threshold must be 0 or an even number from 30 to 90");             \
	PM_DEVICE_DT_INST_DEFINE(inst, codec_pm_action);                                           \
	static struct tlv320aic3104_data part##_data_##inst;                                       \
	static const struct tlv320aic3104_config part##_config_##inst = {                          \
		.variant = &part##_variant,                                                        \
		.bus = I2C_DT_SPEC_INST_GET(inst),                                                 \
		.reset_gpio = GPIO_DT_SPEC_INST_GET_OR(inst, reset_gpios, {0}),                    \
		.supplies =                                                                        \
			{                                                                          \
				[TLV320AIC3104_IOVDD] = TLV320AIC3104_SUPPLY(inst, iovdd_supply),  \
				[TLV320AIC3104_AVDD] = TLV320AIC3104_SUPPLY(inst, avdd_supply),    \
				[TLV320AIC3104_DRVDD] = TLV320AIC3104_SUPPLY(inst, drvdd_supply),  \
				[TLV320AIC3104_DVDD] = TLV320AIC3104_SUPPLY(inst, dvdd_supply),    \
			},                                                                         \
		.mclk_fixed_hz = TLV320AIC3104_MCLK_FIXED_HZ(inst),                                \
		.mclk_dev = TLV320AIC3104_MCLK_DEV(inst),                                          \
		.mclk_subsys = TLV320AIC3104_MCLK_SUBSYS(inst),                                    \
		.mic_bias_level = (uint8_t)DT_INST_PROP_OR(inst, ai3x_micbias_vg, 0),              \
		.output_cm = (uint8_t)DT_INST_PROP(inst, ai3x_ocmv),                               \
		.adc_hpf = (uint8_t)DT_INST_PROP(inst, adc_high_pass_filter),                      \
		.input_left = (uint8_t)DT_INST_ENUM_IDX_OR(inst, left_capture_input,               \
							   TLV320AIC3104_INPUT_LINE2),             \
		.input_right = (uint8_t)DT_INST_ENUM_IDX_OR(inst, right_capture_input,             \
							    TLV320AIC3104_INPUT_LINE2),            \
		.adc_pga = (uint8_t)(DT_INST_PROP(inst, adc_pga_gain) / ADC_PGA_STEP_DIDB),        \
		.agc = TLV320AIC3104_AGC(inst),                                                    \
		.hprcom_vcm_output = DT_INST_PROP(inst, hprcom_vcm_output),                        \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(inst, codec_initialize, PM_DEVICE_DT_INST_GET(inst),                 \
			      &part##_data_##inst, &part##_config_##inst, POST_KERNEL,             \
			      CONFIG_AUDIO_TLV320AIC3104_INIT_PRIORITY, &codec_driver_api);

#define DT_DRV_COMPAT ti_tlv320aic3104
#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)
static const struct tlv320aic3104_variant aic3104_variant = {
	.has_line2_adc = false,
};
DT_INST_FOREACH_STATUS_OKAY_VARGS(TLV320AIC3104_DEFINE, aic3104)
#endif

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT ti_tlv320aic3106
#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)
static const struct tlv320aic3104_variant aic3106_variant = {
	.has_line2_adc = true,
};
DT_INST_FOREACH_STATUS_OKAY_VARGS(TLV320AIC3104_DEFINE, aic3106)
#endif
