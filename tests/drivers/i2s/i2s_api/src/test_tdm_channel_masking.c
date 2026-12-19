/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>
#include <zephyr/drivers/i2s.h>
#include "i2s_api_test.h"

#define PATTERN_BASE 0x1000

/* Like configure_stream(), with a channel disable mask and block size, and returning the
 * i2s_configure() error. RX is also clock controller, as separate TX and RX configurations must
 * match for duplex transfers.
 */
static int configure_with_mask(const struct device *dev, enum i2s_dir dir, uint32_t mask,
			       size_t block_size)
{
	int ret;
	struct i2s_config i2s_cfg = {0};

	i2s_cfg.word_size = 16U;
	i2s_cfg.channels = 2U;
	i2s_cfg.format = I2S_FMT_DATA_FORMAT_I2S;
	i2s_cfg.frame_clk_freq = FRAME_CLK_FREQ;
	i2s_cfg.block_size = block_size;
	i2s_cfg.timeout = TIMEOUT;
	i2s_cfg.options = I2S_OPT_FRAME_CLK_CONTROLLER | I2S_OPT_BIT_CLK_CONTROLLER;
	if (!IS_ENABLED(CONFIG_I2S_TEST_USE_GPIO_LOOPBACK)) {
		i2s_cfg.options |= I2S_OPT_LOOPBACK;
	}
	i2s_cfg.tdm.channel_disable_mask = mask;

	if (dir == I2S_DIR_TX || dir == I2S_DIR_BOTH) {
		i2s_cfg.mem_slab = &tx_mem_slab;
		ret = i2s_configure(dev, I2S_DIR_TX, &i2s_cfg);
		if (ret < 0) {
			return ret;
		}
	}
	if (dir == I2S_DIR_RX || dir == I2S_DIR_BOTH) {
		i2s_cfg.mem_slab = &rx_mem_slab;
		ret = i2s_configure(dev, I2S_DIR_RX, &i2s_cfg);
		if (ret < 0) {
			return ret;
		}
	}
	return 0;
}

static void fill_pattern(int16_t *buf, size_t word_count)
{
	for (size_t i = 0; i < word_count; i++) {
		buf[i] = (int16_t)(PATTERN_BASE + i);
	}
}

static int verify_pattern(const int16_t *buf, size_t frame_count, size_t stride, size_t slot)
{
	size_t offset = 0;

#if (CONFIG_I2S_TEST_ALLOWED_DATA_OFFSET > 0)
	while (offset <= CONFIG_I2S_TEST_ALLOWED_DATA_OFFSET) {
		if (buf[offset * stride + slot] == (int16_t)PATTERN_BASE) {
			break;
		}
		offset++;
	}
	if (offset > CONFIG_I2S_TEST_ALLOWED_DATA_OFFSET) {
		TC_PRINT("RX pattern not found within allowed offset\n");
		return -TC_FAIL;
	}
#endif
	for (size_t i = 0; i + offset < frame_count; i++) {
		int16_t expected = (int16_t)(PATTERN_BASE + i);
		int16_t actual = buf[(i + offset) * stride + slot];

		if (actual != expected) {
			TC_PRINT("mismatch at frame %zu: expected 0x%04x got 0x%04x\n",
				 i, (uint16_t)expected, (uint16_t)actual);
			return -TC_FAIL;
		}
	}
	return TC_PASS;
}

/* Drivers without channel masking support reject a nonzero mask with -EINVAL. Any other error
 * runs the suite, so that it fails instead of being skipped.
 */
bool tdm_channel_masking_supported(const void *global_state)
{
	ARG_UNUSED(global_state);

	if (IS_ENABLED(CONFIG_I2S_NRF_TDM_CHANNEL_MASK_WORKAROUND)) {
		return true;
	}

	return device_is_ready(dev_i2s) &&
	       configure_with_mask(dev_i2s, I2S_DIR_TX, BIT(0), BLOCK_SIZE) != -EINVAL;
}

/** @brief Symmetric mask on TX and RX.
 *
 * - Disabling the same slot on both directions returns success for each bit.
 * - RX content matches the TX pattern in the compacted single-channel layout.
 */
ZTEST_USER(tdm_channel_masking, test_channel_mask_symmetric)
{
	static const uint32_t masks[] = {BIT(0), BIT(1)};
	int ret;
	size_t rx_size;
	char tx_buf[BLOCK_SIZE];
	char rx_buf[BLOCK_SIZE];

	if (!dir_both_supported) {
		ztest_test_skip();
		return;
	}

	for (size_t m = 0; m < ARRAY_SIZE(masks); m++) {
		TC_PRINT("mask=0x%x\n", masks[m]);

		ret = configure_with_mask(dev_i2s, I2S_DIR_BOTH, masks[m], BLOCK_SIZE);
		zassert_equal(ret, 0, "configure failed");

		fill_pattern((int16_t *)tx_buf, BLOCK_SIZE / sizeof(int16_t));
		ret = i2s_buf_write(dev_i2s, tx_buf, BLOCK_SIZE);
		zassert_equal(ret, 0, "TX write failed");

		ret = i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_START);
		zassert_equal(ret, 0, "RX/TX START trigger failed");

		ret = i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_DRAIN);
		zassert_equal(ret, 0, "RX/TX DRAIN trigger failed");

		ret = i2s_buf_read(dev_i2s, rx_buf, &rx_size);
		zassert_equal(ret, 0, "RX read failed");
		zassert_equal(rx_size, BLOCK_SIZE, "unexpected RX size");

		ret = verify_pattern((const int16_t *)rx_buf, BLOCK_SIZE / sizeof(int16_t), 1U, 0U);
		zassert_equal(ret, TC_PASS, "data verify failed");
	}
}

/** @brief Asymmetric TX/RX masks via two configure calls.
 *
 * - One I2S_DIR_TX configure with a mask and one I2S_DIR_RX configure without.
 * - START / DRAIN trigger sequence completes on the masked configuration.
 * - RX receives the TX samples in the slot that TX sends.
 */
ZTEST_USER(tdm_channel_masking, test_channel_mask_asymmetric)
{
	int ret;
	size_t rx_size;
	char tx_buf[BLOCK_SIZE / 2];
	char rx_buf[BLOCK_SIZE];

	if (!dir_both_supported) {
		ztest_test_skip();
		return;
	}

	ret = configure_with_mask(dev_i2s, I2S_DIR_TX, BIT(0), BLOCK_SIZE / 2);
	zassert_equal(ret, 0, "TX configure with mask failed");
	ret = configure_with_mask(dev_i2s, I2S_DIR_RX, 0, BLOCK_SIZE);
	zassert_equal(ret, 0, "RX configure without mask failed");

	fill_pattern((int16_t *)tx_buf, sizeof(tx_buf) / sizeof(int16_t));
	ret = i2s_buf_write(dev_i2s, tx_buf, sizeof(tx_buf));
	zassert_equal(ret, 0, "TX write failed");
	TC_PRINT("%d->OK\n", 1);

	ret = i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_START);
	zassert_equal(ret, 0, "RX/TX START trigger failed");

	ret = i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_DRAIN);
	zassert_equal(ret, 0, "RX/TX DRAIN trigger failed");

	ret = i2s_buf_read(dev_i2s, rx_buf, &rx_size);
	zassert_equal(ret, 0, "RX read failed");
	zassert_equal(rx_size, BLOCK_SIZE, "unexpected RX size");
	TC_PRINT("%d<-OK\n", 1);

	/* TX sends only slot 1, so its samples are every second RX sample. */
	ret = verify_pattern((const int16_t *)rx_buf, sizeof(tx_buf) / sizeof(int16_t), 2U, 1U);
	zassert_equal(ret, TC_PASS, "RX slot 1 data verify failed");
}

/** @brief Partial TX writes while duplex runs with two TX slots and one RX slot.
 *
 * - A 12-byte write returns -EIO, as its 6-byte RX share is not whole words.
 * - A 24-byte write is received as a 12-byte RX block.
 */
ZTEST_USER(tdm_channel_masking, test_channel_mask_partial_write)
{
	int ret;
	size_t rx_size;
	char tx_buf[BLOCK_SIZE] = {0};
	char rx_buf[BLOCK_SIZE / 2];

	if (!dir_both_supported) {
		ztest_test_skip();
		return;
	}

	ret = configure_with_mask(dev_i2s, I2S_DIR_TX, 0, BLOCK_SIZE);
	zassert_equal(ret, 0, "TX configure without mask failed");
	ret = configure_with_mask(dev_i2s, I2S_DIR_RX, BIT(0), BLOCK_SIZE / 2);
	zassert_equal(ret, 0, "RX configure with mask failed");

	/* Queue enough audio to outlast logging the rejected write, and leave a slab block for the
	 * writes below.
	 */
	for (size_t i = 0; i < NUM_TX_BLOCKS - 1; i++) {
		ret = i2s_buf_write(dev_i2s, tx_buf, BLOCK_SIZE);
		zassert_equal(ret, 0, "TX write failed");
	}

	ret = i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_START);
	zassert_equal(ret, 0, "RX/TX START trigger failed");

	ret = i2s_buf_write(dev_i2s, tx_buf, 12U);
	zassert_equal(ret, -EIO, "12-byte TX write should return -EIO, got %d", ret);
	ret = i2s_buf_write(dev_i2s, tx_buf, 24U);
	zassert_equal(ret, 0, "24-byte TX write failed");

	ret = i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_DRAIN);
	zassert_equal(ret, 0, "RX/TX DRAIN trigger failed");

	for (size_t i = 0; i < NUM_TX_BLOCKS; i++) {
		size_t expected = (i < NUM_TX_BLOCKS - 1) ? BLOCK_SIZE / 2 : 12U;

		ret = i2s_buf_read(dev_i2s, rx_buf, &rx_size);
		zassert_equal(ret, 0, "RX read failed");
		zassert_equal(rx_size, expected, "RX block %zu is %zu bytes", i, rx_size);
	}
}

/** @brief TX blocks queued before a duplex start with two TX slots and one RX slot.
 *
 * - A 16-byte block written before RX is configured makes the duplex START return -EIO, as its
 *   8-byte RX share is not above the hardware minimum.
 * - A TX-only START accepts the same blocks.
 */
ZTEST_USER(tdm_channel_masking, test_channel_mask_partial_write_before_start)
{
	int ret;
	char tx_buf[BLOCK_SIZE] = {0};

	if (!dir_both_supported) {
		ztest_test_skip();
		return;
	}

	ret = configure_with_mask(dev_i2s, I2S_DIR_TX, 0, BLOCK_SIZE);
	zassert_equal(ret, 0, "TX configure without mask failed");

	/* Start with a full block so TX is still running when DRAIN is triggered. */
	ret = i2s_buf_write(dev_i2s, tx_buf, BLOCK_SIZE);
	zassert_equal(ret, 0, "TX write failed");
	ret = i2s_buf_write(dev_i2s, tx_buf, 16U);
	zassert_equal(ret, 0, "16-byte TX write failed");

	ret = configure_with_mask(dev_i2s, I2S_DIR_RX, BIT(0), BLOCK_SIZE / 2);
	zassert_equal(ret, 0, "RX configure with mask failed");

	ret = i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_START);
	zassert_equal(ret, -EIO, "RX/TX START trigger should return -EIO, got %d", ret);

	ret = i2s_trigger(dev_i2s, I2S_DIR_TX, I2S_TRIGGER_START);
	zassert_equal(ret, 0, "TX START trigger failed");
	ret = i2s_trigger(dev_i2s, I2S_DIR_TX, I2S_TRIGGER_DRAIN);
	zassert_equal(ret, 0, "TX DRAIN trigger failed");

	/* Let TX finish draining before the next test reconfigures the device. Drivers that do
	 * not report their state, such as nrf_tdm, get a fixed delay instead.
	 */
	if (i2s_get_state(dev_i2s, I2S_DIR_TX) == I2S_STATE_UNKNOWN) {
		k_sleep(K_MSEC(200));
	} else {
		ret = i2s_check_state(dev_i2s, I2S_DIR_TX, I2S_STATE_READY, K_MSEC(200));
		zassert_equal(ret, TC_PASS, "TX did not finish draining");
	}
}

/** @brief Disabling every channel must be rejected at configure.
 *
 * - i2s_configure() returns -EINVAL for TX and for RX when channel_disable_mask
 *   disables all channels.
 */
ZTEST_USER(tdm_channel_masking, test_channel_mask_all_disabled_rejected)
{
	int ret;

	ret = configure_with_mask(dev_i2s, I2S_DIR_TX, BIT_MASK(2), BLOCK_SIZE);
	zassert_equal(ret, -EINVAL, "all-disabled TX mask should return -EINVAL, got %d", ret);

	ret = configure_with_mask(dev_i2s, I2S_DIR_RX, BIT_MASK(2), BLOCK_SIZE);
	zassert_equal(ret, -EINVAL, "all-disabled RX mask should return -EINVAL, got %d", ret);
}

/** @brief Mask with bits beyond channels must be rejected at configure.
 *
 * - i2s_configure() returns -EINVAL when channel_disable_mask has bits at or
 *   above i2s_config.channels.
 */
ZTEST_USER(tdm_channel_masking, test_channel_mask_out_of_range_rejected)
{
	int ret;

	ret = configure_with_mask(dev_i2s, I2S_DIR_BOTH, BIT(2), BLOCK_SIZE);
	zassert_equal(ret, -EINVAL, "out-of-range mask should return -EINVAL, got %d", ret);
}

/** @brief Reconfigure with a different mask cleans up prior state.
 *
 * - Back-to-back configures with different masks each return success.
 * - A transfer completes after each configure.
 */
ZTEST_USER(tdm_channel_masking, test_channel_mask_reconfigure_cycle)
{
	static const uint32_t masks[] = {BIT(0), BIT(1)};
	int ret;
	size_t rx_size;
	char tx_buf[BLOCK_SIZE] = {0};
	char rx_buf[BLOCK_SIZE];

	if (!dir_both_supported) {
		ztest_test_skip();
		return;
	}

	for (size_t i = 0; i < ARRAY_SIZE(masks); i++) {
		TC_PRINT("step %u mask=0x%x\n", (unsigned int)i, masks[i]);

		ret = configure_with_mask(dev_i2s, I2S_DIR_BOTH, masks[i], BLOCK_SIZE);
		zassert_equal(ret, 0, "configure failed");

		ret = i2s_buf_write(dev_i2s, tx_buf, BLOCK_SIZE);
		zassert_equal(ret, 0, "TX write failed");

		ret = i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_START);
		zassert_equal(ret, 0, "RX/TX START trigger failed");

		ret = i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_DRAIN);
		zassert_equal(ret, 0, "RX/TX DRAIN trigger failed");

		ret = i2s_buf_read(dev_i2s, rx_buf, &rx_size);
		zassert_equal(ret, 0, "RX read failed");
		zassert_equal(rx_size, BLOCK_SIZE, "unexpected RX size");
	}
}

/** @brief Reconfiguring one direction drops its previous channel slots.
 *
 * - A duplex transfer with all slots enabled, then an I2S_DIR_TX-only
 *   configure that disables one TX slot.
 * - RX still receives a full block, so no stale TX slot stayed enabled.
 */
ZTEST_USER(tdm_channel_masking, test_channel_mask_reconfigure_single_dir)
{
	int ret;
	size_t rx_size;
	char tx_buf[BLOCK_SIZE] = {0};
	char rx_buf[BLOCK_SIZE];

	if (!dir_both_supported) {
		ztest_test_skip();
		return;
	}

	ret = configure_with_mask(dev_i2s, I2S_DIR_BOTH, 0, BLOCK_SIZE);
	zassert_equal(ret, 0, "configure failed");

	ret = i2s_buf_write(dev_i2s, tx_buf, BLOCK_SIZE);
	zassert_equal(ret, 0, "TX write failed");

	ret = i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_START);
	zassert_equal(ret, 0, "RX/TX START trigger failed");

	ret = i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_DRAIN);
	zassert_equal(ret, 0, "RX/TX DRAIN trigger failed");

	ret = i2s_buf_read(dev_i2s, rx_buf, &rx_size);
	zassert_equal(ret, 0, "RX read failed");
	zassert_equal(rx_size, BLOCK_SIZE, "unexpected RX size");

	ret = configure_with_mask(dev_i2s, I2S_DIR_TX, BIT(1), BLOCK_SIZE / 2);
	zassert_equal(ret, 0, "TX configure with mask failed");

	ret = i2s_buf_write(dev_i2s, tx_buf, BLOCK_SIZE / 2);
	zassert_equal(ret, 0, "TX write failed");

	ret = i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_START);
	zassert_equal(ret, 0, "RX/TX START trigger failed");

	ret = i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_DRAIN);
	zassert_equal(ret, 0, "RX/TX DRAIN trigger failed");

	ret = i2s_buf_read(dev_i2s, rx_buf, &rx_size);
	zassert_equal(ret, 0, "RX read failed");
	zassert_equal(rx_size, BLOCK_SIZE, "unexpected RX size");
}

/* The final read after DRAIN should time out promptly on an empty queue. */
#define TDM8_TIMEOUT_MS 50
#define TDM8_SLOTS      8U
#define TDM8_FRAMES     4U
#define TDM8_BLOCKS     16U
#define TDM8_TX_PREFILL 3U
#define TDM8_MAX_BYTES  (TDM8_FRAMES * TDM8_SLOTS * sizeof(uint32_t))

BUILD_ASSERT(TDM8_MAX_BYTES <= BLOCK_SIZE, "8-slot 32-bit block must fit in i2s_api slab");

struct tdm_slot_case {
	uint8_t tx_slots;
	uint8_t rx_slots;
	uint8_t blocks;
	uint8_t partial_frames;
	struct k_mem_slab *rx_slab;
};

struct tdm_rx_check {
	uint8_t tag[TDM8_SLOTS];
	uint32_t first_pos;
	uint32_t frames;
	uint32_t idx;
	uint32_t lag;
	bool lag_known;
};

static int configure_tdm8_slab(enum i2s_dir dir, uint8_t slots, uint8_t word_size,
			       struct k_mem_slab *slab)
{
	const size_t sample_bytes = word_size == 24U ? sizeof(uint32_t) : word_size / 8U;
	struct i2s_config cfg = {
		.word_size = word_size,
		.channels = TDM8_SLOTS,
		.format = I2S_FMT_DATA_FORMAT_PCM_SHORT,
		.options = I2S_OPT_FRAME_CLK_CONTROLLER | I2S_OPT_BIT_CLK_CONTROLLER,
		.frame_clk_freq = FRAME_CLK_FREQ,
		.mem_slab = slab,
		.block_size = TDM8_FRAMES * POPCOUNT(slots) * sample_bytes,
		.timeout = TDM8_TIMEOUT_MS,
		.tdm.channel_disable_mask = BIT_MASK(TDM8_SLOTS) & ~(uint32_t)slots,
	};

	if (!IS_ENABLED(CONFIG_I2S_TEST_USE_GPIO_LOOPBACK)) {
		cfg.options |= I2S_OPT_LOOPBACK;
	}

	return i2s_configure(dev_i2s, dir, &cfg);
}

static int configure_tdm8(enum i2s_dir dir, uint8_t slots, uint8_t word_size)
{
	return configure_tdm8_slab(dir, slots, word_size,
				   dir == I2S_DIR_RX ? &rx_mem_slab : &tx_mem_slab);
}

static bool tdm8_supported(uint8_t word_size)
{
	int ret;

	if (!dir_both_supported) {
		zassert_false(IS_ENABLED(CONFIG_I2S_NRF_TDM_CHANNEL_MASK_WORKAROUND));
		return false;
	}

	ret = configure_tdm8(I2S_DIR_TX, 0xFFU, word_size);
	if (ret == 0) {
		ret = configure_tdm8(I2S_DIR_RX, 0xFFU, word_size);
	}
	if (ret == -EINVAL && !IS_ENABLED(CONFIG_I2S_NRF_TDM_CHANNEL_MASK_WORKAROUND)) {
		return false;
	}
	zassert_ok(ret, "Cannot configure %u-bit TDM (%d)", word_size, ret);
	return true;
}

static uint32_t tdm8_frames_for(const struct tdm_slot_case *tc, uint32_t total, uint32_t idx)
{
	return (tc->partial_frames != 0U && idx == total / 2U) ? tc->partial_frames : TDM8_FRAMES;
}

static int tdm8_write_block(uint8_t tx_slots, uint32_t first_frame, uint32_t frames,
			    uint8_t word_size)
{
	uint8_t tx_buf[TDM8_MAX_BYTES];
	const uint32_t tx_n = POPCOUNT(tx_slots);
	const uint32_t sample_bytes = word_size / 8U;
	const uint32_t tag_shift = word_size - 4U;
	const uint32_t frame_mask = BIT(tag_shift) - 1U;

	for (uint32_t f = 0U; f < frames; f++) {
		for (uint32_t j = 0U; j < tx_n; j++) {
			uint32_t val = ((j + 1U) << tag_shift) | ((first_frame + f) & frame_mask);
			size_t off = (f * tx_n + j) * sample_bytes;

			if (word_size == 16U) {
				sys_put_le16((uint16_t)val, &tx_buf[off]);
			} else {
				sys_put_le32(val, &tx_buf[off]);
			}
		}
	}

	return i2s_buf_write(dev_i2s, tx_buf, frames * tx_n * sample_bytes);
}

static void tdm8_check_rx(struct tdm_rx_check *chk, const uint8_t *buf, size_t size, uint32_t tx_n,
			  uint32_t rx_n, uint8_t word_size, uint32_t block)
{
	const uint32_t sample_bytes = word_size / 8U;
	const uint32_t tag_shift = word_size - 4U;
	const uint32_t frame_mask = BIT(tag_shift) - 1U;

	for (size_t i = 0U; i < size / sample_bytes; i++, chk->idx++) {
		const uint32_t rx_frame = chk->idx / rx_n;
		const uint32_t pos = chk->idx % rx_n;
		const uint32_t val = (word_size == 16U) ? sys_get_le16(&buf[i * 2U])
							: sys_get_le32(&buf[i * 4U]);
		const uint32_t tag = val >> tag_shift;
		const bool tagged = tag != 0U && tag <= tx_n;

		if (chk->tag[pos] == 0U) {
			zassert_false(tagged, "RX blk %u[%zu]: TX 0x%x in idle slot", block, i,
				      val);
			continue;
		}

		if (!chk->lag_known) {
			if (!tagged) {
				continue;
			}
			zassert_true(pos == chk->first_pos && (val & frame_mask) == 0U,
				     "RX blk %u[%zu]: first TX 0x%x at pos %u", block, i, val, pos);
			zassert_true(rx_frame <= CONFIG_I2S_TEST_ALLOWED_DATA_OFFSET,
				     "RX lag %u > %u", rx_frame,
				     CONFIG_I2S_TEST_ALLOWED_DATA_OFFSET);
			chk->lag = rx_frame;
			chk->lag_known = true;
		}

		if (rx_frame - chk->lag < chk->frames) {
			uint32_t expected =
				((uint32_t)chk->tag[pos] << tag_shift) | (rx_frame - chk->lag);

			zassert_equal(val, expected, "RX blk %u[%zu]: 0x%x != 0x%x", block, i, val,
				      expected);
		}
	}
}

static void tdm8_stream(const struct tdm_slot_case *tc, uint8_t word_size)
{
	uint8_t rx_buf[TDM8_MAX_BYTES];
	struct tdm_rx_check chk = {.first_pos = TDM8_SLOTS};
	const uint32_t tx_n = POPCOUNT(tc->tx_slots);
	const uint32_t rx_n = POPCOUNT(tc->rx_slots);
	const uint32_t sample_bytes = word_size / 8U;
	const uint32_t total = (tc->blocks != 0U) ? tc->blocks : TDM8_BLOCKS;
	const uint32_t prefill = MIN(TDM8_TX_PREFILL, total);
	uint32_t next_frame = 0U;
	uint32_t written = 0U;
	uint32_t read_cnt = 0U;
	bool draining = false;
	size_t size;
	int ret;

	for (uint32_t slot = 0U, pos = 0U; slot < TDM8_SLOTS; slot++) {
		if ((tc->rx_slots & BIT(slot)) == 0U) {
			continue;
		}
		if ((tc->tx_slots & BIT(slot)) != 0U) {
			chk.tag[pos] = POPCOUNT(tc->tx_slots & BIT_MASK(slot)) + 1U;
			chk.first_pos = MIN(chk.first_pos, pos);
		}
		pos++;
	}

	chk.frames = (tc->partial_frames != 0U) ? ((total - 1U) * TDM8_FRAMES + tc->partial_frames)
						: (total * TDM8_FRAMES);

	zassert_ok(configure_tdm8(I2S_DIR_TX, tc->tx_slots, word_size));
	zassert_ok(configure_tdm8_slab(I2S_DIR_RX, tc->rx_slots, word_size,
				       tc->rx_slab != NULL ? tc->rx_slab : &rx_mem_slab));

	for (; written < prefill; written++) {
		uint32_t n = tdm8_frames_for(tc, total, written);

		zassert_ok(tdm8_write_block(tc->tx_slots, next_frame, n, word_size));
		next_frame += n;
	}

	zassert_ok(i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_START));
	if (written == total) {
		zassert_ok(i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_DRAIN));
		draining = true;
	}

	while (read_cnt < total) {
		uint32_t frames = tdm8_frames_for(tc, total, read_cnt);

		ret = i2s_buf_read(dev_i2s, rx_buf, &size);
		zassert_ok(ret, "RX blk %u read failed (%d)", read_cnt, ret);
		zassert_equal(size, frames * rx_n * sample_bytes, "RX blk %u size %zu", read_cnt,
			      size);
		tdm8_check_rx(&chk, rx_buf, size, tx_n, rx_n, word_size, read_cnt);
		read_cnt++;

		if (written < total) {
			uint32_t n = tdm8_frames_for(tc, total, written);

			zassert_ok(tdm8_write_block(tc->tx_slots, next_frame, n, word_size));
			next_frame += n;
			written++;
		} else if (!draining) {
			zassert_ok(i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_DRAIN));
			draining = true;
		}
	}

	ret = i2s_buf_read(dev_i2s, rx_buf, &size);
	zassert_equal(ret, -EAGAIN, "Expected empty RX queue after %u blocks, got %d", total, ret);
	zassert_true(chk.first_pos == TDM8_SLOTS || chk.lag_known, "no TX data received");
}

static void tdm8_run_cases(const struct tdm_slot_case *cases, size_t count)
{
	static const uint8_t widths[] = {16U, 32U};
	bool any_ran = false;

	for (size_t w = 0U; w < ARRAY_SIZE(widths); w++) {
		if (!tdm8_supported(widths[w])) {
			continue;
		}
		any_ran = true;
		for (size_t i = 0U; i < count; i++) {
			tdm8_stream(&cases[i], widths[w]);
		}
	}

	if (!any_ran) {
		ztest_test_skip();
	}
}

ZTEST_USER(tdm_channel_masking, test_tdm8_tx_covers_rx)
{
	static const struct tdm_slot_case cases[] = {
		{0xFFU, 0xFFU},
		{0xFFU, 0x3FU},
		{0xFFU, 0xFCU},
		{0x3FU, 0x0CU},
	};

	tdm8_run_cases(cases, ARRAY_SIZE(cases));
}

ZTEST_USER(tdm_channel_masking, test_tdm8_tx_ends_before_rx)
{
	static const struct tdm_slot_case cases[] = {
		{0x03U, 0x3FU}, {0x03U, 0xFFU}, {0x3FU, 0xFCU},
		{0x0FU, 0x3CU}, {0x03U, 0xFCU}, {0x03U, 0x3FU, 0U, 3U},
		{0x03U, 0x06U}, {0x03U, 0x81U}, {0x03U, 0x0BU},
	};

	tdm8_run_cases(cases, ARRAY_SIZE(cases));
}

ZTEST_USER(tdm_channel_masking, test_tdm8_tx_starts_after_rx)
{
	static const struct tdm_slot_case cases[] = {
		{0xC0U, 0xFCU}, {0xC0U, 0xFFU}, {0xFCU, 0xFFU}, {0xC0U, 0xFCU, 2U},
		{0x82U, 0x81U}, {0x50U, 0x55U}, {0x50U, 0x7FU}, {0xAAU, 0xFFU},
	};

	tdm8_run_cases(cases, ARRAY_SIZE(cases));
}

ZTEST_USER(tdm_channel_masking, test_tdm8_single_tx_slot)
{
	static const struct tdm_slot_case cases[] = {
		{0x01U, 0x03U},
		{0x01U, 0xFFU},
	};

	/* Four frames with one 16-bit TX slot would be only eight bytes. */
	if (!tdm8_supported(32U)) {
		ztest_test_skip();
		return;
	}

	for (size_t i = 0U; i < ARRAY_SIZE(cases); i++) {
		tdm8_stream(&cases[i], 32U);
	}
}

#ifdef CONFIG_I2S_NRF_TDM_CHANNEL_MASK_WORKAROUND
ZTEST(tdm_channel_masking, test_tdm8_compact_rx_slab)
{
	/* Two RX slots occupy 32 bytes, but the physical span needs 128 bytes. */
	K_MEM_SLAB_DEFINE_STATIC(compact_slab, 32U, NUM_RX_BLOCKS, 32U);
	static const struct tdm_slot_case cases[] = {
		{0x03U, 0x81U, 0U, 3U, &compact_slab},
		{0x82U, 0x81U, 2U, 0U, &compact_slab},
	};

	if (CONFIG_I2S_NRF_TDM_RX_STAGE_SIZE < TDM8_MAX_BYTES) {
		zassert_ok(configure_tdm8(I2S_DIR_TX, 0x03U, 32U));
		zassert_ok(configure_tdm8_slab(I2S_DIR_RX, 0x81U, 32U, &compact_slab));
		zassert_ok(tdm8_write_block(0x03U, 0U, TDM8_FRAMES, 32U));
		zassert_equal(i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_START), -EIO);
		zassert_ok(i2s_trigger(dev_i2s, I2S_DIR_TX, I2S_TRIGGER_DROP));
		zassert_equal(k_mem_slab_num_used_get(&compact_slab), 0U);
		return;
	}

	for (size_t i = 0U; i < ARRAY_SIZE(cases); i++) {
		tdm8_stream(&cases[i], 32U);
		zassert_equal(k_mem_slab_num_used_get(&compact_slab), 0U);
	}
}
#endif

ZTEST_USER(tdm_channel_masking, test_tdm8_frame_boundary)
{
	uint8_t buf[TDM8_MAX_BYTES] = {0};
	size_t size;

	if (!IS_ENABLED(CONFIG_I2S_NRF_TDM_CHANNEL_MASK_WORKAROUND)) {
		ztest_test_skip();
		return;
	}

	/* 20 TX bytes map to 40 RX bytes. Neither ends on a frame boundary. */
	zassert_ok(configure_tdm8(I2S_DIR_TX, 0x0FU, 32U));
	zassert_ok(configure_tdm8(I2S_DIR_RX, 0xFFU, 32U));
	zassert_ok(i2s_buf_write(dev_i2s, buf, 20U));
	zassert_equal(i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_START), -EIO);
	zassert_ok(i2s_trigger(dev_i2s, I2S_DIR_TX, I2S_TRIGGER_DROP));

	/* A shorter write containing three complete frames remains legal. */
	for (size_t i = 0U; i < TDM8_TX_PREFILL; i++) {
		zassert_ok(i2s_buf_write(dev_i2s, buf, 48U));
	}
	zassert_ok(i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_START));
	zassert_equal(i2s_buf_write(dev_i2s, buf, 20U), -EIO);
	zassert_ok(i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_DRAIN));
	for (size_t i = 0U; i < TDM8_TX_PREFILL; i++) {
		zassert_ok(i2s_buf_read(dev_i2s, buf, &size));
		zassert_equal(size, 96U);
	}
	zassert_equal(i2s_buf_read(dev_i2s, buf, &size), -EAGAIN);
}

ZTEST_USER(tdm_channel_masking, test_tdm8_workaround_rejections)
{
	static const struct tdm_slot_case bad_cases[] = {
		{0x18U, 0x3CU},
		{0xF0U, 0x3CU},
		{0xFCU, 0x03U},
	};
	uint8_t tx_buf[TDM8_MAX_BYTES] = {0};

	if (!IS_ENABLED(CONFIG_I2S_NRF_TDM_CHANNEL_MASK_WORKAROUND) || !tdm8_supported(16U)) {
		ztest_test_skip();
		return;
	}

	/* 12-byte (3-word) TX block on a shortening layout fails duplex START. */
	zassert_ok(configure_tdm8(I2S_DIR_TX, 0xC0U, 16U));
	zassert_ok(configure_tdm8(I2S_DIR_RX, 0xFCU, 16U));
	zassert_ok(i2s_buf_write(dev_i2s, tx_buf, 12U));
	zassert_equal(i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_START), -EIO);
	zassert_ok(i2s_trigger(dev_i2s, I2S_DIR_TX, I2S_TRIGGER_DROP));

	/* Reject 8-bit and 24-bit samples when the first word needs compensation. */
	zassert_ok(configure_tdm8(I2S_DIR_TX, 0x0FU, 8U));
	zassert_ok(configure_tdm8(I2S_DIR_RX, 0xFFU, 8U));
	zassert_ok(i2s_buf_write(dev_i2s, tx_buf, TDM8_FRAMES * 4U));
	zassert_equal(i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_START), -EIO);
	zassert_ok(i2s_trigger(dev_i2s, I2S_DIR_TX, I2S_TRIGGER_DROP));

	zassert_ok(configure_tdm8(I2S_DIR_TX, 0x0FU, 24U));
	zassert_ok(configure_tdm8(I2S_DIR_RX, 0xFFU, 24U));
	zassert_ok(i2s_buf_write(dev_i2s, tx_buf, TDM8_FRAMES * 4U * sizeof(uint32_t)));
	zassert_equal(i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_START), -EIO);
	zassert_ok(i2s_trigger(dev_i2s, I2S_DIR_TX, I2S_TRIGGER_DROP));

	/* Unsupported layouts fail duplex START, while direct reconfigure and simplex TX work. */
	for (size_t i = 0U; i < ARRAY_SIZE(bad_cases); i++) {
		zassert_ok(configure_tdm8(I2S_DIR_TX, bad_cases[i].tx_slots, 16U));
		zassert_ok(configure_tdm8(I2S_DIR_RX, bad_cases[i].rx_slots, 16U));
		zassert_ok(tdm8_write_block(bad_cases[i].tx_slots, 0U, TDM8_FRAMES, 16U));
		zassert_equal(i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_START), -EIO);
		zassert_ok(i2s_trigger(dev_i2s, I2S_DIR_TX, I2S_TRIGGER_DROP));
	}

	zassert_ok(i2s_buf_write(dev_i2s, tx_buf, TDM8_FRAMES * POPCOUNT(0xFCU) * 2U));
	zassert_ok(i2s_trigger(dev_i2s, I2S_DIR_TX, I2S_TRIGGER_START));
	zassert_ok(i2s_trigger(dev_i2s, I2S_DIR_TX, I2S_TRIGGER_DRAIN));
	if (i2s_get_state(dev_i2s, I2S_DIR_TX) == I2S_STATE_UNKNOWN) {
		k_sleep(K_MSEC(200));
	} else {
		zassert_equal(i2s_check_state(dev_i2s, I2S_DIR_TX, I2S_STATE_READY, K_MSEC(200)),
			      TC_PASS);
	}
}
