/*
 * Copyright (c) 2026 Mario Paja
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <soc.h>
#include <zephyr/ztest.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/i2s.h>

#define I2S_NODE  DT_ALIAS(i2s)
#define MCLK_NODE DT_ALIAS(i2s_mclk)

#define FRAME_RATE 44100U
#define MCLK_RATE  (256U * FRAME_RATE)

/* F4, F7 and older L4 SAIs have no MCKEN: MCLK runs only while the sub-block is enabled */
#if defined(SAI_xCR1_MCKEN)
#define HAS_MCKEN true
#else
#define HAS_MCKEN false
#endif

/* About 23 ms of 16-bit stereo audio: the stream still runs while MCLK is checked */
#define BLOCK_SIZE 4096U

K_MEM_SLAB_DEFINE_STATIC(tx_slab, BLOCK_SIZE, 2, 32);

ZTEST(i2s_mclk, test_mclk_rate)
{
	const struct device *sai = DEVICE_DT_GET(I2S_NODE);
	const struct device *mclk = DEVICE_DT_GET(MCLK_NODE);
	struct i2s_config cfg = {
		.word_size = 16,
		.channels = 2,
		.format = I2S_FMT_DATA_FORMAT_I2S,
		.options = 0, /* controller for both bit and frame clocks */
		.frame_clk_freq = FRAME_RATE,
		.mem_slab = &tx_slab,
		.block_size = BLOCK_SIZE,
		.timeout = 0,
	};
	uint32_t rate = 0;

	zassert_true(device_is_ready(sai));
	zassert_true(device_is_ready(mclk));

	/* MCLK is only configured, and the sub-block enabled, by i2s_configure() */
	zassert_equal(clock_control_on(mclk, NULL), -EAGAIN);
	zassert_equal(clock_control_get_rate(mclk, NULL, &rate), -ENODATA);

	zassert_ok(i2s_configure(sai, I2S_DIR_TX, &cfg));
	zassert_ok(clock_control_on(mclk, NULL));
	zassert_ok(clock_control_get_rate(mclk, NULL, &rate));

	/* MCKDIV is an integer, so allow 2% error */
	zassert_within(rate, MCLK_RATE, MCLK_RATE / 50U, "mclk rate %u", rate);

	SAI_Block_TypeDef *regs = (SAI_Block_TypeDef *)DT_REG_ADDR(I2S_NODE);
	void *block;

	/* RM: MCKEN must not be cleared while the sub-block is enabled */
	zassert_not_equal(regs->CR1 & SAI_xCR1_SAIEN, 0U, "free-running controller disabled");
	zassert_equal(clock_control_off(mclk, NULL), HAS_MCKEN ? -EBUSY : 0);
	zassert_ok(clock_control_get_rate(mclk, NULL, &rate));

	/* A controller with a gated bit clock stays disabled until START */
	cfg.options = I2S_OPT_BIT_CLK_GATED;
	zassert_ok(i2s_configure(sai, I2S_DIR_TX, &cfg));
	zassert_equal(regs->CR1 & SAI_xCR1_SAIEN, 0U, "gated controller enabled before START");

	/*
	 * RM: MCKEN switches MCLK on and off while the sub-block is disabled.
	 * Without MCKEN, MCLK only runs while the sub-block is enabled.
	 */
	zassert_ok(clock_control_off(mclk, NULL));
	zassert_ok(clock_control_off(mclk, NULL), "MCLK already off");
	zassert_equal(clock_control_get_rate(mclk, NULL, &rate), HAS_MCKEN ? -ENODATA : 0);
	zassert_equal(clock_control_on(mclk, NULL), HAS_MCKEN ? 0 : -EAGAIN);
	zassert_equal(clock_control_on(mclk, NULL), HAS_MCKEN ? 0 : -EAGAIN, "MCLK already on");
	zassert_ok(clock_control_get_rate(mclk, NULL, &rate));

	/* MCKEN cannot be set once START has enabled the sub-block */
	zassert_ok(clock_control_off(mclk, NULL));
	zassert_ok(k_mem_slab_alloc(&tx_slab, &block, K_NO_WAIT));
	memset(block, 0, BLOCK_SIZE);
	zassert_ok(i2s_write(sai, block, BLOCK_SIZE));
	zassert_ok(i2s_trigger(sai, I2S_DIR_TX, I2S_TRIGGER_START));
	zassert_not_equal(regs->CR1 & SAI_xCR1_SAIEN, 0U, "sub-block not enabled by START");
	zassert_equal(clock_control_on(mclk, NULL), HAS_MCKEN ? -EBUSY : 0);
	zassert_ok(i2s_trigger(sai, I2S_DIR_TX, I2S_TRIGGER_DROP));

	/* DROP disables the gated controller */
	zassert_equal(clock_control_on(mclk, NULL), HAS_MCKEN ? 0 : -EAGAIN);
	zassert_ok(clock_control_get_rate(mclk, NULL, &rate));
}

ZTEST_SUITE(i2s_mclk, NULL, NULL, NULL, NULL, NULL);
