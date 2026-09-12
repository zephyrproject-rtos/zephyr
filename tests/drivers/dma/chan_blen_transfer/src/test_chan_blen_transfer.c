/*
 * Copyright (c) 2016 Intel Corporation
 * Copyright (c) 2024 STMicroelectronics
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Verify zephyr dma memory to memory transfer
 * @details
 * - Test Steps
 *   -# Set dma channel configuration including source/dest addr, burstlen
 *   -# Set direction memory-to-memory
 *   -# Start transfer
 * - Expected Results
 *   -# Data is transferred correctly from src to dest
 */

#include <string.h>

#include <zephyr/cache.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/ztest.h>

#include "dma_test.h"

#define GUARD_BUF_SIZE (16)
#define TEST_BUF_SIZE (48)

static const char test_pattern[TEST_BUF_SIZE] = "It is harder to be kind than to be wise........";

static DMA_TEST_BUF char tx_data[TEST_BUF_SIZE];
static DMA_TEST_BUF char rx_data[TEST_BUF_SIZE + GUARD_BUF_SIZE];

#if CONFIG_DMA_TRANSFER_LONG_BLOCK_SIZE > 0
#define LONG_BUF_SIZE CONFIG_DMA_TRANSFER_LONG_BLOCK_SIZE

static DMA_TEST_BUF uint8_t long_tx_data[LONG_BUF_SIZE];
static DMA_TEST_BUF uint8_t long_rx_data[LONG_BUF_SIZE + GUARD_BUF_SIZE];
#endif

static K_SEM_DEFINE(transfer_end_sem, 0, 1);
static int dma_complete_status;

static int check_overflow_buffer(const uint8_t *buf, int len)
{
	for (int i = 0; i < len; ++i) {
		if (buf[i] != 0xA5) {
			return 1;
		}
	}

	return 0;
}

static void test_done(const struct device *dma_dev, void *arg,
		      uint32_t id, int status)
{
	dma_complete_status = status;
	k_sem_give((struct k_sem *)arg);
}

static int test_task(const struct device *dma, uint32_t chan_id, uint32_t blen)
{
	struct dma_config dma_cfg = { 0 };
	struct dma_block_config dma_block_cfg = { 0 };
	int res;

	if (!device_is_ready(dma)) {
		TC_PRINT("dma controller device is not ready\n");
		return TC_FAIL;
	}

	dma_cfg.channel_direction = MEMORY_TO_MEMORY;
	dma_cfg.source_data_size = 1U;
	dma_cfg.dest_data_size = 1U;
	dma_cfg.source_burst_length = blen;
	dma_cfg.dest_burst_length = blen;
	dma_cfg.dma_callback = test_done;
	dma_cfg.user_data = &transfer_end_sem;
	dma_cfg.complete_callback_en = 0U;
	dma_cfg.error_callback_dis = 0U;
	dma_cfg.block_count = 1U;
	dma_cfg.head_block = &dma_block_cfg;
#ifdef CONFIG_DMA_MCUX_TEST_SLOT_START
	dma_cfg.dma_slot = CONFIG_DMA_MCUX_TEST_SLOT_START;
#endif

	TC_PRINT("Preparing DMA Controller: Name=%s, Chan_ID=%u, BURST_LEN=%u\n",
		 dma->name, chan_id, blen >> 3);

	TC_PRINT("Starting the transfer\n");
	(void)memcpy(tx_data, test_pattern, TEST_BUF_SIZE);
	(void)memset(rx_data, 0, TEST_BUF_SIZE);
	(void)memset(rx_data + TEST_BUF_SIZE, 0xA5, GUARD_BUF_SIZE);
	dma_block_cfg.block_size = TEST_BUF_SIZE;
#ifdef CONFIG_DMA_64BIT
	dma_block_cfg.source_address = (uint64_t)tx_data;
	dma_block_cfg.dest_address = (uint64_t)rx_data;
#else
	dma_block_cfg.source_address = (uint32_t)tx_data;
	dma_block_cfg.dest_address = (uint32_t)rx_data;
#endif

	if (dma_config(dma, chan_id, &dma_cfg)) {
		TC_PRINT("ERROR: transfer\n");
		return TC_FAIL;
	}

	k_sem_reset(&transfer_end_sem);

	/*
	 * Flush tx_data so the DMA reads committed data from memory, and
	 * invalidate rx_data (including guard area) so the CPU will not observe
	 * stale cache lines after the DMA writes to it.
	 */
	sys_cache_data_flush_range(tx_data, TEST_BUF_SIZE);
	sys_cache_data_flush_and_invd_range(rx_data, TEST_BUF_SIZE + GUARD_BUF_SIZE);

	if (dma_start(dma, chan_id)) {
		TC_PRINT("ERROR: transfer\n");
		return TC_FAIL;
	}

	/*
	 * Use a timeout to ensure the test never deadlocks
	 * even if the DMA driver is buggy and doesn't call
	 * the registered user callback.
	 */
	res = k_sem_take(&transfer_end_sem, K_MSEC(2000));
	if (res == -EAGAIN) {
		TC_PRINT("ERROR: transfer timeout (dma_callback not called)\n");
		if (dma_stop(dma, chan_id)) {
			TC_PRINT("ERROR: failed to stop DMA transfer");
		}
		return TC_FAIL;
	} /* else: res == 0 (-EBUSY cannot have been returned here)*/

	if (dma_complete_status != DMA_STATUS_COMPLETE) {
		TC_PRINT("DMA transfer error\n");
		return TC_FAIL;
	}

	/*
	 * Invalidate rx_data again after DMA completion to ensure the CPU reads
	 * what the DMA actually wrote, not any speculatively cached lines.
	 */
	sys_cache_data_invd_range(rx_data, TEST_BUF_SIZE + GUARD_BUF_SIZE);

	TC_PRINT("DMA transfer successful\n");
	TC_PRINT("%s\n", rx_data);
	if (strcmp(tx_data, rx_data) != 0) {
		return TC_FAIL;
	}
	if (check_overflow_buffer(rx_data + TEST_BUF_SIZE, GUARD_BUF_SIZE)) {
		TC_PRINT("Guard pattern has been overwritten.");
		return TC_FAIL;
	}
	return TC_PASS;
}

/* Run the transfer on every channel the board or the driver gives the test. */
static void run_dma_m2m_test(const struct dma_test_dev *td, uint32_t blen)
{
	struct dma_test_channels chans;

	zassert_ok(dma_test_channels_get(td, DMA_TEST_MAX_CHANNELS, &chans));

	for (size_t i = 0; i < chans.count; i++) {
		zassert_true(test_task(td->dev, chans.id[i], blen) == TC_PASS,
			     "%s failed chan %u burst %u", td->dev->name, chans.id[i], blen);
	}

	dma_test_channels_put(td, &chans);
}

/* Generate one set of test cases per DMA controller under test so a failure
 * on one controller does not prevent the remaining controllers from running.
 */
#define DEFINE_DMA_M2M_BURST8_TESTS(idx, _)                                                        \
	ZTEST(dma_m2m, test_dma##idx##_m2m_burst8)                                                 \
	{                                                                                          \
		run_dma_m2m_test(&dma_test_devs[idx], 8);                                          \
	}

LISTIFY(DMA_TEST_DEV_COUNT, DEFINE_DMA_M2M_BURST8_TESTS, ())

/* Skipped on a controller the board limits to shorter bursts. */
#define DEFINE_DMA_M2M_BURST16_TESTS(idx, _)                                                       \
	ZTEST(dma_m2m, test_dma##idx##_m2m_burst16)                                                \
	{                                                                                          \
		if (dma_test_devs[idx].max_burst_length != 0 &&                                    \
		    dma_test_devs[idx].max_burst_length < 16) {                                    \
			ztest_test_skip();                                                         \
		}                                                                                  \
		run_dma_m2m_test(&dma_test_devs[idx], 16);                                         \
	}

LISTIFY(DMA_TEST_DEV_COUNT, DEFINE_DMA_M2M_BURST16_TESTS, ())

#if CONFIG_DMA_TRANSFER_LONG_BLOCK_SIZE > 0 || CONFIG_DMA_TRANSFER_OVERSIZE_BLOCK_SIZE > 0
/* One block, one-byte data and bursts, so the block size is the loop count. */
static void one_block_config(struct dma_config *cfg, struct dma_block_config *blk, uintptr_t src,
			     uintptr_t dst, uint32_t size)
{
	*cfg = (struct dma_config){0};
	*blk = (struct dma_block_config){0};

	cfg->channel_direction = MEMORY_TO_MEMORY;
	cfg->source_data_size = 1U;
	cfg->dest_data_size = 1U;
	cfg->source_burst_length = 1U;
	cfg->dest_burst_length = 1U;
	cfg->dma_callback = test_done;
	cfg->user_data = &transfer_end_sem;
	cfg->block_count = 1U;
	cfg->head_block = blk;
#ifdef CONFIG_DMA_MCUX_TEST_SLOT_START
	cfg->dma_slot = CONFIG_DMA_MCUX_TEST_SLOT_START;
#endif

	blk->block_size = size;
	blk->source_address = src;
	blk->dest_address = dst;
}
#endif

#if CONFIG_DMA_TRANSFER_LONG_BLOCK_SIZE > 0
static void run_dma_m2m_long_block_test(const struct dma_test_dev *td)
{
	const struct device *dma = td->dev;
	struct dma_test_channels chans;
	struct dma_config cfg;
	struct dma_block_config blk;
	uint32_t chan;

	zassert_true(device_is_ready(dma), "%s not ready", dma->name);
	zassert_ok(dma_test_channels_get(td, 1, &chans));
	chan = chans.id[0];

	for (size_t i = 0; i < LONG_BUF_SIZE; i++) {
		long_tx_data[i] = (uint8_t)(i * 7U + (i >> 8));
	}
	(void)memset(long_rx_data, 0, LONG_BUF_SIZE);
	(void)memset(long_rx_data + LONG_BUF_SIZE, 0xA5, GUARD_BUF_SIZE);

	one_block_config(&cfg, &blk, (uintptr_t)long_tx_data, (uintptr_t)long_rx_data,
			 LONG_BUF_SIZE);
	zassert_ok(dma_config(dma, chan, &cfg), "%s chan %u: config failed", dma->name, chan);

	k_sem_reset(&transfer_end_sem);
	sys_cache_data_flush_range(long_tx_data, LONG_BUF_SIZE);
	sys_cache_data_flush_and_invd_range(long_rx_data, LONG_BUF_SIZE + GUARD_BUF_SIZE);

	zassert_ok(dma_start(dma, chan), "%s chan %u: start failed", dma->name, chan);
	if (k_sem_take(&transfer_end_sem, K_MSEC(2000)) != 0) {
		(void)dma_stop(dma, chan);
		zassert_unreachable("%s chan %u: callback not called", dma->name, chan);
	}
	zassert_equal(dma_complete_status, DMA_STATUS_COMPLETE, "%s chan %u: status %d", dma->name,
		      chan, dma_complete_status);

	sys_cache_data_invd_range(long_rx_data, LONG_BUF_SIZE + GUARD_BUF_SIZE);
	zassert_mem_equal(long_rx_data, long_tx_data, LONG_BUF_SIZE, "%s chan %u: data mismatch",
			  dma->name, chan);
	zassert_false(check_overflow_buffer(long_rx_data + LONG_BUF_SIZE, GUARD_BUF_SIZE),
		      "%s chan %u: guard overwritten", dma->name, chan);

	struct dma_status status;

	zassert_ok(dma_get_status(dma, chan, &status), "%s chan %u: get_status failed", dma->name,
		   chan);
	zassert_false(status.busy, "%s chan %u: still busy after completion", dma->name, chan);

#ifdef CONFIG_DMA_TRANSFER_LONG_BLOCK_RELOAD
	zassert_equal(dma_reload(dma, chan, (uintptr_t)long_tx_data, (uintptr_t)long_rx_data,
				 LONG_BUF_SIZE),
		      -EINVAL, "%s chan %u: long reload not rejected", dma->name, chan);

	/*
	 * A short reload after the long block must run alone. A channel left
	 * holding the finished last piece runs that again first, and signals
	 * completion before the reload has been copied.
	 */
	(void)memcpy(tx_data, test_pattern, TEST_BUF_SIZE);
	(void)memset(rx_data, 0, TEST_BUF_SIZE);
	(void)memset(rx_data + TEST_BUF_SIZE, 0xA5, GUARD_BUF_SIZE);
	sys_cache_data_flush_range(tx_data, TEST_BUF_SIZE);
	sys_cache_data_flush_and_invd_range(rx_data, TEST_BUF_SIZE + GUARD_BUF_SIZE);
	k_sem_reset(&transfer_end_sem);

	zassert_ok(dma_reload(dma, chan, (uintptr_t)tx_data, (uintptr_t)rx_data, TEST_BUF_SIZE),
		   "%s chan %u: short reload failed", dma->name, chan);
	zassert_ok(dma_start(dma, chan), "%s chan %u: start after reload failed", dma->name, chan);
	if (k_sem_take(&transfer_end_sem, K_MSEC(2000)) != 0) {
		(void)dma_stop(dma, chan);
		zassert_unreachable("%s chan %u: reload callback not called", dma->name, chan);
	}
	zassert_equal(dma_complete_status, DMA_STATUS_COMPLETE, "%s chan %u: reload status %d",
		      dma->name, chan, dma_complete_status);

	sys_cache_data_invd_range(rx_data, TEST_BUF_SIZE + GUARD_BUF_SIZE);
	zassert_mem_equal(rx_data, tx_data, TEST_BUF_SIZE, "%s chan %u: reload data mismatch",
			  dma->name, chan);
	zassert_false(check_overflow_buffer(rx_data + TEST_BUF_SIZE, GUARD_BUF_SIZE),
		      "%s chan %u: reload guard overwritten", dma->name, chan);
	(void)dma_stop(dma, chan);
#endif

	dma_test_channels_put(td, &chans);
}

#define DEFINE_DMA_M2M_LONG_BLOCK_TESTS(idx, _)                                                    \
	ZTEST(dma_m2m, test_dma##idx##_m2m_chan0_long_block)                                       \
	{                                                                                          \
		run_dma_m2m_long_block_test(&dma_test_devs[idx]);                                  \
	}

LISTIFY(DMA_TEST_DEV_COUNT, DEFINE_DMA_M2M_LONG_BLOCK_TESTS, ())
#endif

#if CONFIG_DMA_TRANSFER_OVERSIZE_BLOCK_SIZE > 0
static void run_dma_m2m_oversize_block_test(const struct dma_test_dev *td)
{
	const struct device *dma = td->dev;
	struct dma_test_channels chans;
	struct dma_config cfg;
	struct dma_block_config blk;
	unsigned int key;
	uint32_t chan;
	int ret;

	zassert_true(device_is_ready(dma), "%s not ready", dma->name);
	zassert_ok(dma_test_channels_get(td, 1, &chans));
	chan = chans.id[0];

	/* Rejected before anything is queued, so the small buffers are enough. */
	one_block_config(&cfg, &blk, (uintptr_t)tx_data, (uintptr_t)rx_data,
			 CONFIG_DMA_TRANSFER_OVERSIZE_BLOCK_SIZE);
	ret = dma_config(dma, chan, &cfg);

	key = irq_lock();
	irq_unlock(key);
	zassert_true(arch_irq_unlocked(key), "%s chan %u: config returned with interrupts locked",
		     dma->name, chan);
	zassert_equal(ret, -EINVAL, "%s chan %u: config returned %d", dma->name, chan, ret);

	zassert_equal(test_task(dma, chan, 8), TC_PASS,
		      "%s chan %u: transfer after a rejected config failed", dma->name, chan);

	dma_test_channels_put(td, &chans);
}

#define DEFINE_DMA_M2M_OVERSIZE_BLOCK_TESTS(idx, _)                                                \
	ZTEST(dma_m2m, test_dma##idx##_m2m_chan0_oversize_block)                                   \
	{                                                                                          \
		run_dma_m2m_oversize_block_test(&dma_test_devs[idx]);                              \
	}

LISTIFY(DMA_TEST_DEV_COUNT, DEFINE_DMA_M2M_OVERSIZE_BLOCK_TESTS, ())
#endif
