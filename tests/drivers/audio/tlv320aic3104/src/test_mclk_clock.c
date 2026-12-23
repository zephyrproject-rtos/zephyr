/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * MCLK from the devicetree "mclk" clock against audio_codec_cfg.mclk_freq.
 *
 * Registers (SLAS510G): R3 D7 PLL enable, D6-D3 Q, D2-D0 P (Table 10-9); R101 D0
 * CODEC_CLKIN, 1 = CLKDIV_OUT, 0 = PLLDIV_OUT (Table 10-101). 12.288 MHz at 48 kHz is
 * Q = 2 without the PLL; 44.1 kHz needs the PLL.
 */

#include "fake_clock.h"
#include "tlv320aic3104_emul.h"

#include <errno.h>
#include <zephyr/audio/codec.h>
#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/ztest.h>

#define FIXED_NODE    DT_NODELABEL(tlv320aic3104_fixed_mclk)
#define PROVIDER_NODE DT_NODELABEL(tlv320aic3104_provider_mclk)
#define NO_CLOCK_NODE DT_NODELABEL(tlv320aic3104_no_reset_gpio)

#define PROVIDER_CELL 7U

#define REG_PLL_A       0x03U
#define REG_CODEC_CLKIN 0x65U

#define PLL_A_Q2_NO_PLL     0x10U
#define PLL_A_PLL_ENABLE    0x80U
#define CODEC_CLKIN_CLKDIV  0x01U
#define CODEC_CLKIN_PLLDIV  0x00U
#define REG_UNTOUCHED_VALUE 0x55U

struct codec_under_test {
	const struct device *dev;
	const struct emul *target;
};

static const struct codec_under_test fixed_mclk = {
	.dev = DEVICE_DT_GET(FIXED_NODE),
	.target = EMUL_DT_GET(FIXED_NODE),
};

static const struct codec_under_test provider_mclk = {
	.dev = DEVICE_DT_GET(PROVIDER_NODE),
	.target = EMUL_DT_GET(PROVIDER_NODE),
};

static const struct codec_under_test no_mclk = {
	.dev = DEVICE_DT_GET(NO_CLOCK_NODE),
	.target = EMUL_DT_GET(NO_CLOCK_NODE),
};

static int configure_dai(const struct codec_under_test *codec, uint32_t mclk_freq,
			 uint32_t sample_rate, audio_dai_type_t dai_type)
{
	struct audio_codec_cfg cfg = {
		.mclk_freq = mclk_freq,
		.dai_type = dai_type,
		.dai_cfg.i2s.frame_clk_freq = sample_rate,
		.dai_cfg.i2s.word_size = 16,
		.dai_route = AUDIO_ROUTE_PLAYBACK,
	};

	tlv320aic3104_emul_reset(codec->target);
	tlv320aic3104_emul_set_val(codec->target, 0, REG_PLL_A, REG_UNTOUCHED_VALUE);

	return audio_codec_configure(codec->dev, &cfg);
}

static int configure(const struct codec_under_test *codec, uint32_t mclk_freq, uint32_t sample_rate)
{
	return configure_dai(codec, mclk_freq, sample_rate, AUDIO_DAI_TYPE_I2S);
}

static void check_12288k_at_48k(const struct codec_under_test *codec)
{
	zassert_equal(tlv320aic3104_emul_last_val(codec->target, 0, REG_PLL_A), PLL_A_Q2_NO_PLL);
	zassert_equal(tlv320aic3104_emul_last_val(codec->target, 0, REG_CODEC_CLKIN),
		      CODEC_CLKIN_CLKDIV);
}

static void check_codec_untouched(const struct codec_under_test *codec)
{
	zassert_equal(tlv320aic3104_emul_last_val(codec->target, 0, REG_PLL_A), REG_UNTOUCHED_VALUE,
		      "the codec was reset or written");
}

static void before_each(void *fixture)
{
	ARG_UNUSED(fixture);

	fake_clock_reset();
}

ZTEST_SUITE(tlv320_mclk, NULL, NULL, before_each, NULL, NULL);

ZTEST(tlv320_mclk, test_dt_clock_used_when_cfg_rate_is_zero)
{
	zassert_ok(configure(&fixed_mclk, 0, 48000));
	check_12288k_at_48k(&fixed_mclk);
}

ZTEST(tlv320_mclk, test_dt_clock_overrides_cfg_rate)
{
	/* 11.2896 MHz would need the PLL for 48 kHz */
	zassert_ok(configure(&fixed_mclk, 11289600, 48000));
	check_12288k_at_48k(&fixed_mclk);
}

ZTEST(tlv320_mclk, test_dt_clock_44k1_uses_pll)
{
	zassert_ok(configure(&fixed_mclk, 0, 44100));
	zassert_equal(tlv320aic3104_emul_last_val(fixed_mclk.target, 0, REG_PLL_A) &
			      PLL_A_PLL_ENABLE,
		      PLL_A_PLL_ENABLE);
	zassert_equal(tlv320aic3104_emul_last_val(fixed_mclk.target, 0, REG_CODEC_CLKIN),
		      CODEC_CLKIN_PLLDIV);
}

ZTEST(tlv320_mclk, test_cfg_rate_used_without_dt_clock)
{
	zassert_ok(configure(&no_mclk, 12288000, 48000));
	check_12288k_at_48k(&no_mclk);
}

ZTEST(tlv320_mclk, test_no_rate_at_all_rejected)
{
	zassert_equal(configure(&no_mclk, 0, 48000), -EINVAL);
	check_codec_untouched(&no_mclk);
}

ZTEST(tlv320_mclk, test_provider_rate_used_and_provider_switched_on)
{
	zassert_ok(configure(&provider_mclk, 0, 48000));
	check_12288k_at_48k(&provider_mclk);
	zassert_equal(fake_clock_on_count(), 1);
	zassert_equal(fake_clock_last_subsys(), PROVIDER_CELL);
}

ZTEST(tlv320_mclk, test_provider_already_on_is_not_an_error)
{
	fake_clock_set_on_result(-EALREADY);

	zassert_ok(configure(&provider_mclk, 0, 48000));
	check_12288k_at_48k(&provider_mclk);
}

ZTEST(tlv320_mclk, test_provider_enable_failure_rejected)
{
	fake_clock_set_on_result(-EIO);

	zassert_equal(configure(&provider_mclk, 0, 48000), -EIO);
	check_codec_untouched(&provider_mclk);
}

ZTEST(tlv320_mclk, test_provider_rate_failure_leaves_provider_off)
{
	fake_clock_set_rate_result(-ENOTSUP);

	zassert_equal(configure(&provider_mclk, 12288000, 48000), -ENOTSUP);
	zassert_equal(fake_clock_on_count(), 0);
	check_codec_untouched(&provider_mclk);
}

ZTEST(tlv320_mclk, test_unsupported_dai_leaves_provider_off)
{
	zassert_equal(configure_dai(&provider_mclk, 0, 48000, AUDIO_DAI_TYPE_PCM), -ENOTSUP);
	zassert_equal(fake_clock_on_count(), 0);
}

ZTEST(tlv320_mclk, test_unreachable_rate_leaves_provider_off)
{
	zassert_not_ok(configure(&provider_mclk, 0, 96000));
	zassert_equal(fake_clock_on_count(), 0);
}
