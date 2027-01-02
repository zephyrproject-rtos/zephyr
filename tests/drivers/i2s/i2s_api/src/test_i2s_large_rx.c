/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Benjamin DELPY (gentilkiwi) <benjamin@gentilkiwi.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include "i2s_api_test.h"

#if defined(CONFIG_I2S_TEST_LARGE_RX_BLOCKS)

#define LARGE_RX_MAX_BLOCK_SIZE 8192U
#define LARGE_RX_SLAB_BLOCKS    4U
#define LARGE_RX_PRELOAD_BLOCKS 3U
#define LARGE_RX_READ_BLOCKS    8U
#define LARGE_RX_FRAME_BYTES   (2U * sizeof(uint16_t))

/* The largest tested cache line is the P4 L2 line of 128 bytes. */
K_MEM_SLAB_DEFINE_STATIC(large_rx_slab, LARGE_RX_MAX_BLOCK_SIZE, LARGE_RX_SLAB_BLOCKS, 128U);
K_MEM_SLAB_DEFINE_STATIC(large_tx_slab, LARGE_RX_MAX_BLOCK_SIZE, LARGE_RX_SLAB_BLOCKS, 128U);

static bool large_rx_cleanup_needed;

static void large_rx_check_slabs(void)
{
	zassert_equal(k_mem_slab_num_free_get(&large_rx_slab), LARGE_RX_SLAB_BLOCKS,
		      "RX blocks were not returned");
	zassert_equal(k_mem_slab_num_free_get(&large_tx_slab), LARGE_RX_SLAB_BLOCKS,
		      "TX blocks were not returned");
}

static void large_rx_after(void *fixture)
{
	ARG_UNUSED(fixture);

	if (large_rx_cleanup_needed) {
		int ret = i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_DROP);

		large_rx_cleanup_needed = false;
		zassert_equal(ret, 0, "RX/TX cleanup failed: %d", ret);
		large_rx_check_slabs();
	}
}

static void large_rx_configure(size_t block_size)
{
	struct i2s_config config = {
		.word_size = 16U,
		.channels = 2U,
		.format = I2S_FMT_DATA_FORMAT_I2S,
		.options = I2S_OPT_FRAME_CLK_CONTROLLER | I2S_OPT_BIT_CLK_CONTROLLER,
		.frame_clk_freq = 48000U,
		.mem_slab = &large_tx_slab,
		.block_size = block_size,
		.timeout = 2000,
	};
	int ret;

	zassert_not_null(dev_i2s, "RX/TX device not found");
	zassert_true(device_is_ready(dev_i2s), "RX/TX device is not ready");
	large_rx_check_slabs();

	ret = i2s_configure(dev_i2s, I2S_DIR_TX, &config);
	zassert_equal(ret, 0, "TX configuration failed: %d", ret);
	config.mem_slab = &large_rx_slab;
	ret = i2s_configure(dev_i2s, I2S_DIR_RX, &config);
	zassert_equal(ret, 0, "RX configuration failed: %d", ret);
	large_rx_cleanup_needed = true;
}

static void large_rx_write(size_t block_size, uint32_t *next_frame)
{
	void *block;
	uint16_t *samples;
	int ret;

	ret = k_mem_slab_alloc(&large_tx_slab, &block, K_MSEC(2000));
	zassert_equal(ret, 0, "TX allocation failed: %d", ret);
	samples = block;
	for (size_t i = 0U; i < block_size / sizeof(*samples); i += 2U) {
		uint16_t value = (uint16_t)(*next_frame);

		samples[i] = value;
		samples[i + 1U] = (uint16_t)~value;
		(*next_frame)++;
	}

	ret = i2s_write(dev_i2s, block, block_size);
	if (ret != 0) {
		k_mem_slab_free(&large_tx_slab, block);
	}
	zassert_equal(ret, 0, "TX write failed: %d", ret);
}

static void large_rx_read(size_t block_size, uint32_t *next_frame, bool first_block)
{
	void *block;
	uint16_t *samples;
	size_t size;
	size_t frames = block_size / LARGE_RX_FRAME_BYTES;
	size_t first_frame = 0U;
	size_t i;
	uint16_t expected = 0U;
	uint16_t actual_left = 0U;
	uint16_t actual_right = 0U;
	int ret;

	ret = i2s_read(dev_i2s, &block, &size);
	zassert_equal(ret, 0, "RX read failed: %d", ret);
	if (size != block_size) {
		k_mem_slab_free(&large_rx_slab, block);
		zassert_equal(size, block_size, "Incorrect RX block size");
		return;
	}
	samples = block;

	/* Only startup may contain the board's documented loopback delay. */
	if (first_block) {
		size_t allowed = MIN((size_t)CONFIG_I2S_TEST_ALLOWED_DATA_OFFSET, frames - 1U);

		for (first_frame = 0U; first_frame <= allowed; first_frame++) {
			expected = (uint16_t)(*next_frame);
			if (samples[2U * first_frame] == expected &&
			    samples[2U * first_frame + 1U] == (uint16_t)~expected) {
				break;
			}
		}
		if (first_frame > allowed) {
			k_mem_slab_free(&large_rx_slab, block);
			zassert_true(false, "RX startup offset exceeds %zu frames", allowed);
			return;
		}
	}

	/* Keep the expected frame across blocks; do not resynchronize at a chunk boundary. */
	for (i = first_frame; i < frames; i++) {
		expected = (uint16_t)(*next_frame);
		actual_left = samples[2U * i];
		actual_right = samples[2U * i + 1U];
		if (actual_left != expected || actual_right != (uint16_t)~expected) {
			break;
		}
		(*next_frame)++;
	}

	k_mem_slab_free(&large_rx_slab, block);
	zassert_equal(i, frames, "RX mismatch at frame %zu: expected %u, got %u/%u", i,
		      (uint32_t)expected, (uint32_t)actual_left, (uint32_t)actual_right);
}

static void large_rx_transfer(size_t block_size)
{
	int ret;

	large_rx_configure(block_size);
	for (uint32_t round = 0U; round < 2U; round++) {
		uint32_t tx_frame = 0x1000U + round * 0x4000U;
		uint32_t rx_frame = tx_frame;

		for (uint32_t i = 0U; i < LARGE_RX_PRELOAD_BLOCKS; i++) {
			large_rx_write(block_size, &tx_frame);
		}
		ret = i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_START);
		zassert_equal(ret, 0, "RX/TX START failed: %d", ret);

		for (uint32_t i = 0U; i < LARGE_RX_READ_BLOCKS; i++) {
			large_rx_read(block_size, &rx_frame, i == 0U);
			if (i + 1U < LARGE_RX_READ_BLOCKS) {
				large_rx_write(block_size, &tx_frame);
			}
		}

		/* Keep TX queued until all checked RX data has arrived, then restart without
		 * reconfiguring either stream. A new seed detects data left over
		 * from the first run.
		 */
		ret = i2s_trigger(dev_i2s, I2S_DIR_BOTH, I2S_TRIGGER_DROP);
		zassert_equal(ret, 0, "RX/TX DROP failed: %d", ret);
		large_rx_check_slabs();
	}
	large_rx_cleanup_needed = false;
}

ZTEST(i2s_large_rx, test_rx_4096)
{
	large_rx_transfer(4096U);
}

ZTEST(i2s_large_rx, test_rx_8192)
{
	large_rx_transfer(8192U);
}

ZTEST_SUITE(i2s_large_rx, NULL, NULL, NULL, large_rx_after, NULL);

#endif /* CONFIG_I2S_TEST_LARGE_RX_BLOCKS */
