/*
 * Copyright (c) 2016 Intel Corporation.
 * Copyright (c) 2021 Linaro Limited.
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Verify zephyr dma memory to memory transfer loops
 * @details
 * - Test Steps
 *   -# Set dma channel configuration including source/dest addr, burstlen
 *   -# Set direction memory-to-memory
 *   -# Start transfer
 *   -# Move to next dest addr
 *   -# Back to first step
 * - Expected Results
 *   -# Data is transferred correctly from src to dest, for each loop
 */

#include <string.h>

#include <zephyr/kernel.h>

#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/pm/device.h>
#include <zephyr/ztest.h>

#include "dma_test.h"

/* in millisecond */
#define SLEEPTIME 250

#define TRANSFER_LOOPS (4)

#define TRANSFER_SIZE DMA_TEST_TRANSFER_SIZE

static DMA_TEST_BUF uint8_t tx_data[TRANSFER_SIZE];
static DMA_TEST_BUF uint8_t rx_data[TRANSFER_LOOPS][TRANSFER_SIZE];

volatile uint32_t transfer_count;
volatile uint32_t done;
static struct dma_config dma_cfg = {0};
static struct dma_block_config dma_block_cfg = {0};
static int test_case_id;

static void test_transfer(const struct device *dev, uint32_t id)
{
	transfer_count++;
	if (transfer_count < TRANSFER_LOOPS) {
		dma_block_cfg.block_size = sizeof(tx_data);
#ifdef CONFIG_DMA_64BIT
		dma_block_cfg.source_address = (uint64_t)tx_data;
		dma_block_cfg.dest_address = (uint64_t)rx_data[transfer_count];
#else
		dma_block_cfg.source_address = (uint32_t)tx_data;
		dma_block_cfg.dest_address = (uint32_t)rx_data[transfer_count];
#endif
		/*
		 * Flush tx_data so DMA reads committed data, and invalidate the
		 * next rx slot so the CPU will not see stale cache lines after
		 * the DMA writes to it.
		 */
		sys_cache_data_flush_range(tx_data, sizeof(tx_data));
		sys_cache_data_invd_range(rx_data[transfer_count], sizeof(rx_data[0]));

		zassert_ok(dma_config(dev, id, &dma_cfg), "Not able to config transfer %d",
			   transfer_count + 1);
		zassert_ok(dma_start(dev, id), "Not able to start next transfer %d",
			   transfer_count + 1);
	}
}

static void dma_user_callback(const struct device *dma_dev, void *arg,
			      uint32_t id, int status)
{
	/* test case is done so ignore the interrupt */
	if (done) {
		return;
	}

	zassert_false(status < 0, "DMA could not proceed, an error occurred\n");

#ifdef CONFIG_DMAMUX_STM32
	/* the channel is the DMAMUX's one
	 * the device is the DMAMUX, given through
	 * the stream->user_data by the dma_stm32_irq_handler
	 */
	test_transfer((const struct device *)arg, id);
#else
	test_transfer(dma_dev, id);
#endif /* CONFIG_DMAMUX_STM32 */
}

static void prepare_buffers(void)
{
	memset(tx_data, 0, sizeof(tx_data));

	for (int i = 0; i < TRANSFER_SIZE; i++) {
		tx_data[i] = i;
	}

	memset(rx_data, 0, sizeof(rx_data));
}

static void prepare_config(const struct device *dma)
{
	dma_cfg.channel_direction = MEMORY_TO_MEMORY;
	dma_cfg.source_data_size = 1U;
	dma_cfg.dest_data_size = 1U;
	dma_cfg.source_burst_length = 1U;
	dma_cfg.dest_burst_length = 1U;
#ifdef CONFIG_DMAMUX_STM32
	dma_cfg.user_data = (void *)dma;
#else
	dma_cfg.user_data = NULL;
#endif /* CONFIG_DMAMUX_STM32 */
	dma_cfg.dma_callback = dma_user_callback;
	dma_cfg.block_count = 1U;
	dma_cfg.head_block = &dma_block_cfg;

#ifdef CONFIG_DMA_MCUX_TEST_SLOT_START
	dma_cfg.dma_slot = CONFIG_DMA_MCUX_TEST_SLOT_START;
#endif

	transfer_count = 0;
	done = 0;
	dma_block_cfg.block_size = sizeof(tx_data);
#ifdef CONFIG_DMA_64BIT
	dma_block_cfg.source_address = (uint64_t)tx_data;
	dma_block_cfg.dest_address = (uint64_t)rx_data[transfer_count];
#else
	dma_block_cfg.source_address = (uint32_t)tx_data;
	dma_block_cfg.dest_address = (uint32_t)rx_data[transfer_count];
#endif
	/*
	 * Flush tx_data to memory before DMA reads it, and invalidate the first
	 * rx slot so the CPU will not observe stale cache lines after the DMA
	 * writes to it.
	 */
	sys_cache_data_flush_range(tx_data, sizeof(tx_data));
	sys_cache_data_flush_and_invd_range(rx_data[0], sizeof(rx_data[0]));
}

static int verify_loops(void)
{
	TC_PRINT("Each RX buffer should contain the full TX buffer string.\n");

	/*
	 * Invalidate all rx slots before reading so the CPU sees what the DMA
	 * wrote, not stale cache lines.
	 */
	sys_cache_data_invd_range(rx_data, sizeof(rx_data));

	for (int i = 0; i < TRANSFER_LOOPS; i++) {
		TC_PRINT("RX data Loop %d\n", i);
		if (memcmp(tx_data, rx_data[i], TRANSFER_SIZE)) {
			return TC_FAIL;
		}
	}

	return TC_PASS;
}

static int test_loop(const struct dma_test_dev *td)
{
	const struct device *dma = td->dev;
	struct dma_test_channels chans;
	uint32_t chan_id;

	test_case_id = 0;
	TC_PRINT("DMA memory to memory transfer started\n");

	prepare_buffers();

	if (!device_is_ready(dma)) {
		TC_PRINT("dma controller device is not ready\n");
		return TC_FAIL;
	}

	TC_PRINT("Preparing DMA Controller: %s\n", dma->name);
	prepare_config(dma);

	zassert_ok(dma_test_channels_get(td, 1, &chans));
	chan_id = chans.id[0];
	TC_PRINT("Starting the transfer on channel %d and waiting for 1 second\n", chan_id);

	if (dma_config(dma, chan_id, &dma_cfg)) {
		TC_PRINT("ERROR: transfer config (%d)\n", chan_id);
		return TC_FAIL;
	}

	if (dma_start(dma, chan_id)) {
		TC_PRINT("ERROR: transfer start (%d)\n", chan_id);
		return TC_FAIL;
	}

	k_sleep(K_MSEC(SLEEPTIME));

	if (transfer_count < TRANSFER_LOOPS) {
		transfer_count = TRANSFER_LOOPS;
		TC_PRINT("ERROR: unfinished transfer\n");
		if (dma_stop(dma, chan_id)) {
			TC_PRINT("ERROR: transfer stop\n");
		}
		return TC_FAIL;
	}

	if (verify_loops() != TC_PASS) {
		return TC_FAIL;
	}

	dma_test_channels_put(td, &chans);

	TC_PRINT("Finished DMA: %s\n", dma->name);
	return TC_PASS;
}

static int test_loop_suspend_resume(const struct dma_test_dev *td)
{
	const struct device *dma = td->dev;
	struct dma_test_channels chans;
	uint32_t chan_id;
	int res = 0;

	test_case_id = 1;
	TC_PRINT("DMA memory to memory transfer started\n");

	prepare_buffers();

	if (!device_is_ready(dma)) {
		TC_PRINT("dma controller device is not ready\n");
		return TC_FAIL;
	}

	TC_PRINT("Preparing DMA Controller: %s\n", dma->name);
	prepare_config(dma);

	zassert_ok(dma_test_channels_get(td, 1, &chans));
	chan_id = chans.id[0];
	TC_PRINT("Starting the transfer on channel %d and waiting for 1 second\n", chan_id);

	unsigned int irq_key;

	if (dma_config(dma, chan_id, &dma_cfg)) {
		TC_PRINT("ERROR: transfer config (%d)\n", chan_id);
		return TC_FAIL;
	}

	if (dma_start(dma, chan_id)) {
		TC_PRINT("ERROR: transfer start (%d)\n", chan_id);
		return TC_FAIL;
	}

	/* Try multiple times to suspend the transfers */
	uint32_t tc = transfer_count;

	do {
		irq_key = irq_lock();
		res = dma_suspend(dma, chan_id);
		if (res == -ENOSYS) {
			done = 1;
			TC_PRINT("suspend not supported\n");
			dma_stop(dma, chan_id);
			ztest_test_skip();
			return TC_SKIP;
		}
		tc = transfer_count;
		irq_unlock(irq_key);
		k_busy_wait(100);
	} while (tc != transfer_count);

	if (transfer_count == TRANSFER_LOOPS) {
		/*
		 * The DMA controller is too quick - we couldn't suspend any transfer!
		 * Don't treat as a failure but warn that dma_resume() was not tested
		 * and skip the test.
		 */
		TC_PRINT("WARNING: could not suspend any transfer (DMA too fast?)\n");
		TC_PRINT("         dma_resume() will not be tested for %s\n", dma->name);

		if (dma_stop(dma, chan_id)) {
			TC_PRINT("ERROR: transfer stop\n");
			return TC_FAIL;
		}
		dma_test_channels_put(td, &chans);
		ztest_test_skip();
	}
	TC_PRINT("suspended after %d transfers occurred\n", transfer_count);

	/* Now sleep */
	k_sleep(K_MSEC(SLEEPTIME));

	/* If we failed to suspend we failed */
	if (transfer_count == TRANSFER_LOOPS) {
		TC_PRINT("ERROR: failed to suspend transfers\n");
		if (dma_stop(dma, chan_id)) {
			TC_PRINT("ERROR: transfer stop\n");
		}
		return TC_FAIL;
	}
	TC_PRINT("resuming after %d transfers occurred\n", transfer_count);

	res = dma_resume(dma, chan_id);
	TC_PRINT("Resumed transfers\n");
	if (res != 0) {
		TC_PRINT("ERROR: resume failed, channel %d, result %d", chan_id, res);
		if (dma_stop(dma, chan_id)) {
			TC_PRINT("ERROR: transfer stop\n");
		}
		return TC_FAIL;
	}

	k_sleep(K_MSEC(SLEEPTIME));

	TC_PRINT("Transfer count %d\n", transfer_count);
	if (transfer_count < TRANSFER_LOOPS) {
		transfer_count = TRANSFER_LOOPS;
		TC_PRINT("ERROR: unfinished transfer\n");
		if (dma_stop(dma, chan_id)) {
			TC_PRINT("ERROR: transfer stop\n");
		}
		return TC_FAIL;
	}

	if (verify_loops() != TC_PASS) {
		return TC_FAIL;
	}

	dma_test_channels_put(td, &chans);

	TC_PRINT("Finished DMA: %s\n", dma->name);
	return TC_PASS;
}

/**
 * @brief Check if the device is in valid power state.
 *
 * @param dev Device instance.
 * @param expected Device expected power state.
 *
 * @retval true If device is in correct power state.
 * @retval false If device is not in correct power state.
 */
static bool check_dev_power_state(const struct device *dev, enum pm_device_state expected)
{
#if CONFIG_PM_DEVICE_RUNTIME
	enum pm_device_state state;

	if (pm_device_state_get(dev, &state) == 0) {
		if (expected != state) {
			TC_PRINT("ERROR: device %s is incorrect power state"
				 " (current state = %s, expected = %s)\n",
				 dev->name, pm_device_state_str(state),
				 pm_device_state_str(expected));
			return false;
		}

		return true;
	}

	TC_PRINT("ERROR: unable to get power state of %s", dev->name);
	return false;
#else
	return true;
#endif /* CONFIG_PM_DEVICE_RUNTIME */
}

static int test_loop_repeated_start_stop(const struct dma_test_dev *td)
{
	const struct device *dma = td->dev;
	struct dma_test_channels chans;
	uint32_t chan_id;

	if (!check_dev_power_state(dma, PM_DEVICE_STATE_SUSPENDED) &&
	    !check_dev_power_state(dma, PM_DEVICE_STATE_OFF)) {
		TC_PRINT("ERROR: device %s is not in the correct init power state", dma->name);
		return TC_FAIL;
	}

	test_case_id = 0;
	TC_PRINT("DMA memory to memory transfer started\n");
	TC_PRINT("Preparing DMA Controller\n");

	prepare_buffers();

	if (!device_is_ready(dma)) {
		TC_PRINT("dma controller device is not ready\n");
		return TC_FAIL;
	}

	prepare_config(dma);

	zassert_ok(dma_test_channels_get(td, 1, &chans));
	chan_id = chans.id[0];
	TC_PRINT("Starting the transfer on channel %d and waiting for 1 second\n", chan_id);

	if (dma_config(dma, chan_id, &dma_cfg)) {
		TC_PRINT("ERROR: transfer config (%d)\n", chan_id);
		return TC_FAIL;
	}

	int res = dma_stop(dma, chan_id);

	if (res == -ENOSYS) {
		TC_PRINT("Stop not supported.\n");
		ztest_test_skip();
	}
	if (res) {
		TC_PRINT("ERROR: transfer stop on stopped channel (%d)\n", chan_id);
		return TC_FAIL;
	}

	if (!check_dev_power_state(dma, PM_DEVICE_STATE_SUSPENDED) &&
	    !check_dev_power_state(dma, PM_DEVICE_STATE_OFF)) {
		TC_PRINT("ERROR: device %s is not in the correct power state", dma->name);
		return TC_FAIL;
	}

	if (dma_start(dma, chan_id)) {
		TC_PRINT("ERROR: transfer start (%d)\n", chan_id);
		return TC_FAIL;
	}

	if (!check_dev_power_state(dma, PM_DEVICE_STATE_ACTIVE)) {
		return TC_FAIL;
	}

	k_sleep(K_MSEC(SLEEPTIME));

	if (transfer_count < TRANSFER_LOOPS) {
		transfer_count = TRANSFER_LOOPS;
		TC_PRINT("ERROR: unfinished transfer\n");
		if (dma_stop(dma, chan_id)) {
			TC_PRINT("ERROR: transfer stop\n");
		}
		return TC_FAIL;
	}

	if (verify_loops() != TC_PASS) {
		return TC_FAIL;
	}

	TC_PRINT("Finished: DMA\n");

	if (dma_stop(dma, chan_id)) {
		TC_PRINT("ERROR: transfer stop (%d)\n", chan_id);
		return TC_FAIL;
	}

	if (!check_dev_power_state(dma, PM_DEVICE_STATE_SUSPENDED) &&
	    !check_dev_power_state(dma, PM_DEVICE_STATE_OFF)) {
		TC_PRINT("ERROR: device %s is not in the correct power state", dma->name);
		return TC_FAIL;
	}

	if (dma_stop(dma, chan_id)) {
		TC_PRINT("ERROR: repeated transfer stop (%d)\n", chan_id);
		return TC_FAIL;
	}

	dma_test_channels_put(td, &chans);

	return TC_PASS;
}

/* Generate one set of test cases per DMA controller under test so a failure
 * or skip on one controller does not prevent the remaining controllers from
 * running.
 */
#define DEFINE_DMA_M2M_LOOP_TESTS(idx, _)                                                          \
	ZTEST(dma_m2m_loop, test_dma##idx##_m2m_loop)                                              \
	{                                                                                          \
		zassert_true(test_loop(&dma_test_devs[idx]) == TC_PASS, "%s failed loop transfer", \
			     dma_test_devs[idx].dev->name);                                        \
	}                                                                                          \
	ZTEST(dma_m2m_loop, test_dma##idx##_m2m_loop_suspend_resume)                               \
	{                                                                                          \
		zassert_true(test_loop_suspend_resume(&dma_test_devs[idx]) == TC_PASS,             \
			     "%s failed loop suspend resume", dma_test_devs[idx].dev->name);       \
	}                                                                                          \
	ZTEST(dma_m2m_loop, test_dma##idx##_m2m_loop_repeated_start_stop)                          \
	{                                                                                          \
		zassert_true(test_loop_repeated_start_stop(&dma_test_devs[idx]) == TC_PASS,        \
			     "%s failed repeated start stop", dma_test_devs[idx].dev->name);       \
	}

LISTIFY(DMA_TEST_DEV_COUNT, DEFINE_DMA_M2M_LOOP_TESTS, ())

ZTEST_SUITE(dma_m2m_loop, NULL, NULL, NULL, NULL, NULL);
