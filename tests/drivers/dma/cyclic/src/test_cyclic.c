/*
 * Copyright (c) 2025 Andriy Gelman
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Verify zephyr dma memory to memory cyclic transfer
 * @details
 * - Test Steps
 *   -# Set dma configuration for cyclic configuration
 *   -# Start transfer tx -> rx
 *   -# Wait for a block transfer to complete
 *   -# Suspend transfer and check tx/rx contents match
 *   -# Invalidate rx data and resume transfer
 *   -# Wait for a block transfer to complete
 *   -# Stop transfer and check tx/rx contents match
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/cache.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/ztest.h>

#include "dma_test.h"

#define GUARD_BUF_SIZE (16)

/* Whole words, the transfer moves 4 bytes at a time. */
#define XFER_SIZE ROUND_DOWN(MIN(DMA_TEST_TRANSFER_SIZE, 4096), 4)

static DMA_TEST_BUF uint8_t tx_data[XFER_SIZE];
static DMA_TEST_BUF uint8_t rx_data[XFER_SIZE + GUARD_BUF_SIZE];

K_SEM_DEFINE(xfer_sem, 0, 1);

static struct dma_config dma_cfg;
static struct dma_block_config dma_block_cfgs;

static int check_overflow_buffer(const char *buf, int len)
{
	for (int i = 0; i < len; ++i) {
		if (buf[i] != 0xA5) {
			return 1;
		}
	}

	return 0;
}

static void dma_callback(const struct device *dma_dev, void *user_data,
			    uint32_t channel, int status)
{
	k_sem_give(&xfer_sem);
}

/*
 * The DMA engine may not be cache coherent. rx_data can share its last
 * cache line with other data, so it is flushed before it is invalidated:
 * a bare invalidate could discard that data's pending writes.
 */
static void sync_rx_data(void)
{
	sys_cache_data_flush_and_invd_range(rx_data, sizeof(rx_data));
}


static int test_cyclic(const struct dma_test_dev *td)
{
	const struct device *dma = td->dev;
	struct dma_test_channels chans;
	uint32_t chan_id;

	TC_PRINT("Preparing DMA Controller\n");

	for (int i = 0; i < XFER_SIZE; i++) {
		tx_data[i] = i;
	}
	(void)memset(rx_data, 0, XFER_SIZE);
	(void)memset(rx_data + XFER_SIZE, 0xA5, GUARD_BUF_SIZE);
	sys_cache_data_flush_range(tx_data, sizeof(tx_data));
	sync_rx_data();

	if (!device_is_ready(dma)) {
		TC_PRINT("dma controller device is not ready\n");
		return TC_FAIL;
	}

	dma_cfg.channel_direction = MEMORY_TO_MEMORY;
	dma_cfg.source_data_size = 4U;
	dma_cfg.dest_data_size = 4U;
	dma_cfg.source_burst_length = 4U;
	dma_cfg.dest_burst_length = 4U;
	dma_cfg.user_data = NULL;
	dma_cfg.dma_callback = dma_callback;
	dma_cfg.block_count = 1;
	dma_cfg.head_block = &dma_block_cfgs;
	dma_cfg.complete_callback_en = true; /* per block completion */
	dma_cfg.cyclic = 1;

	zassert_ok(dma_test_channels_get(td, 1, &chans));
	chan_id = chans.id[0];

	dma_block_cfgs.block_size = XFER_SIZE;

	dma_block_cfgs.source_address = (uint32_t)(tx_data);
	dma_block_cfgs.dest_address = (uint32_t)(rx_data);

	TC_PRINT("Configuring cyclic transfer on channel %d\n", chan_id);

	if (dma_config(dma, chan_id, &dma_cfg)) {
		TC_PRINT("ERROR: transfer config (%d)\n", chan_id);
		return TC_FAIL;
	}

	TC_PRINT("Starting cyclic transfer on channel %d and waiting for first block to complete\n",
		 chan_id);

	if (dma_start(dma, chan_id)) {
		TC_PRINT("ERROR: transfer start (%d)\n", chan_id);
		return TC_FAIL;
	}

	if (k_sem_take(&xfer_sem, K_MSEC(10)) != 0) {
		TC_PRINT("Timed out waiting for xfers\n");
		return TC_FAIL;
	}

	if (dma_suspend(dma, chan_id) != 0) {
		TC_PRINT("Failed to suspend transfer\n");
		return TC_FAIL;
	}

	sync_rx_data();
	if (memcmp(tx_data, rx_data, XFER_SIZE)) {
		TC_PRINT("Failed to verify tx/rx in the first cycle.\n");
		return TC_FAIL;
	}
	if (check_overflow_buffer(rx_data + XFER_SIZE, GUARD_BUF_SIZE)) {
		TC_PRINT("rx_data guard pattern has been overwritten.");
		return TC_FAIL;
	}

	k_sem_reset(&xfer_sem);

	/* reset rx_data to validate that transfer cycles */
	memset(rx_data, 0, sizeof(rx_data));
	(void)memset(rx_data + XFER_SIZE, 0xA5, GUARD_BUF_SIZE);
	sync_rx_data();

	if (dma_resume(dma, chan_id) != 0) {
		TC_PRINT("Failed to resume transfer\n");
		return TC_FAIL;
	}

	if (k_sem_take(&xfer_sem, K_MSEC(10)) != 0) {
		TC_PRINT("Timed out waiting for xfers\n");
		return TC_FAIL;
	}

	if (dma_stop(dma, chan_id) != 0) {
		TC_PRINT("Failed to stop dma\n");
		return TC_FAIL;
	}

	sync_rx_data();
	if (memcmp(tx_data, rx_data, XFER_SIZE)) {
		TC_PRINT("Failed to verify tx/rx in the second cycle.\n");
		return TC_FAIL;
	}
	if (check_overflow_buffer(rx_data + XFER_SIZE, GUARD_BUF_SIZE)) {
		TC_PRINT("rx_data guard pattern has been overwritten.");
		return TC_FAIL;
	}

	dma_test_channels_put(td, &chans);

	TC_PRINT("Finished: DMA Cyclic test\n");
	return TC_PASS;
}

/* One test case per DMA controller the board says does cyclic transfers. */
#define DEFINE_DMA_M2M_CYCLIC_TESTS(idx, _)                                                        \
	COND_CODE_1(DMA_TEST_INST_HAS(idx, cyclic), (DMA_M2M_CYCLIC_TEST(idx)), ())

#define DMA_M2M_CYCLIC_TEST(idx)                                                                   \
	ZTEST(dma_m2m_cyclic, test_dma##idx##_m2m_cyclic)                                          \
	{                                                                                          \
		zassert_true(test_cyclic(&dma_test_devs[idx]) == TC_PASS,                          \
			     "%s failed cyclic transfer", dma_test_devs[idx].dev->name);           \
	}

LISTIFY(DMA_TEST_DEV_COUNT, DEFINE_DMA_M2M_CYCLIC_TESTS, ())

ZTEST_SUITE(dma_m2m_cyclic, NULL, NULL, NULL, NULL, NULL);
