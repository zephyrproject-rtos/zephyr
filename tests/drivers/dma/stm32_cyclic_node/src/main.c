/*
 * Copyright (c) 2026 Mario Paja
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Check that the linked-list node of a cyclic GPDMA transfer reaches RAM.
 *
 * The node is first written for the "old" buffers and forced to RAM, then written for the
 * "new" buffers. If the second write stays in the data cache, the DMA loads the old node at
 * the end of the first block and overwrites old_rx.
 */

#include <string.h>
#include <zephyr/cache.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#define CHANNEL    8
#define BLOCK_SIZE 32768

static const struct device *const dma = DEVICE_DT_GET(DT_NODELABEL(gpdma1));
static atomic_t completed;
static atomic_t errors;

static void callback(const struct device *dev, void *user_data, uint32_t channel, int status)
{
	if (status < 0) {
		atomic_inc(&errors);
	} else if (status == DMA_STATUS_COMPLETE) {
		atomic_inc(&completed);
	}
}

static int configure(const uint8_t *tx, uint8_t *rx)
{
	struct dma_block_config block = {
		.source_address = (uint32_t)tx,
		.dest_address = (uint32_t)rx,
		.block_size = BLOCK_SIZE,
		.source_reload_en = 1,
		.dest_reload_en = 1,
	};
	struct dma_config cfg = {
		.channel_direction = MEMORY_TO_MEMORY,
		.source_data_size = 4,
		.dest_data_size = 4,
		.source_burst_length = 4,
		.dest_burst_length = 4,
		.block_count = 1,
		.cyclic = 1,
		.head_block = &block,
		.dma_callback = callback,
	};

	return dma_config(dma, CHANNEL, &cfg);
}

ZTEST(stm32_cyclic_node, test_node_reaches_ram)
{
	static __aligned(32) uint8_t old_tx[BLOCK_SIZE];
	static __aligned(32) uint8_t old_rx[BLOCK_SIZE];
	static __aligned(32) uint8_t new_tx[BLOCK_SIZE];
	static __aligned(32) uint8_t new_rx[BLOCK_SIZE];

	zassert_true(device_is_ready(dma));

	memset(old_tx, 0xA5, sizeof(old_tx));
	memset(old_rx, 0, sizeof(old_rx));
	memset(new_rx, 0, sizeof(new_rx));
	for (size_t i = 0; i < sizeof(new_tx); i++) {
		new_tx[i] = (uint8_t)(i * 7);
	}

	/* Leave the node of the old buffers in RAM. This transfer is never started. */
	zassert_ok(configure(old_tx, old_rx));
	zassert_ok(dma_stop(dma, CHANNEL));
	zassert_ok(sys_cache_data_flush_and_invd_all());

	zassert_ok(configure(new_tx, new_rx));
	zassert_ok(dma_start(dma, CHANNEL));
	k_msleep(20);
	zassert_ok(dma_stop(dma, CHANNEL));

	sys_cache_data_invd_range(old_rx, sizeof(old_rx));
	sys_cache_data_invd_range(new_rx, sizeof(new_rx));

	TC_PRINT("blocks completed: %ld, errors: %ld\n", atomic_get(&completed),
		 atomic_get(&errors));

	zassert_equal(atomic_get(&errors), 0, "DMA transfer error");
	zassert_true(atomic_get(&completed) >= 2, "the transfer did not cycle");
	for (size_t i = 0; i < sizeof(old_rx); i++) {
		zassert_equal(old_rx[i], 0, "stale node: the DMA wrote to the old buffer");
	}
	zassert_mem_equal(new_rx, new_tx, sizeof(new_rx));
}

/* Reload a running channel: it must keep running and switch buffers at the next block */
ZTEST(stm32_cyclic_node, test_reload_running)
{
	static __aligned(32) uint8_t old_tx[BLOCK_SIZE];
	static __aligned(32) uint8_t old_rx[BLOCK_SIZE];
	static __aligned(32) uint8_t new_tx[BLOCK_SIZE];
	static __aligned(32) uint8_t new_rx[BLOCK_SIZE];

	memset(old_tx, 0x5A, sizeof(old_tx));
	memset(new_tx, 0xC3, sizeof(new_tx));
	memset(old_rx, 0, sizeof(old_rx));
	memset(new_rx, 0, sizeof(new_rx));
	sys_cache_data_flush_and_invd_all();
	atomic_set(&completed, 0);

	zassert_ok(configure(old_tx, old_rx));
	zassert_ok(dma_start(dma, CHANNEL));
	zassert_equal(dma_reload(dma, CHANNEL, (uint32_t)new_tx, (uint32_t)new_rx, BLOCK_SIZE / 2),
		      -EINVAL, "the block size of a cyclic channel is fixed");
	zassert_ok(dma_reload(dma, CHANNEL, (uint32_t)new_tx, (uint32_t)new_rx, BLOCK_SIZE));
	k_msleep(20);
	zassert_ok(dma_stop(dma, CHANNEL));

	sys_cache_data_invd_range(new_rx, sizeof(new_rx));
	zassert_true(atomic_get(&completed) >= 2, "reload stopped the transfer");
	zassert_mem_equal(new_rx, new_tx, sizeof(new_rx), "the new node was not used");
}

static void stop_from_isr(struct k_timer *timer)
{
	atomic_set((atomic_t *)timer->user_data, dma_stop(dma, CHANNEL));
}

/* Stopping a running channel must not sleep: a k_timer handler runs in an ISR */
ZTEST(stm32_cyclic_node, test_stop_in_isr)
{
	static __aligned(32) uint8_t tx[BLOCK_SIZE];
	static __aligned(32) uint8_t rx[BLOCK_SIZE];
	static atomic_t stop_ret = ATOMIC_INIT(-1);
	struct k_timer timer;

	k_timer_init(&timer, stop_from_isr, NULL);
	timer.user_data = &stop_ret;

	zassert_ok(configure(tx, rx));
	zassert_ok(dma_start(dma, CHANNEL));
	k_timer_start(&timer, K_MSEC(5), K_NO_WAIT);
	k_msleep(20);

	zassert_ok(atomic_get(&stop_ret), "stop in ISR failed");
	zassert_ok(configure(tx, rx), "the channel was not released");
	zassert_ok(dma_stop(dma, CHANNEL));
}

ZTEST_SUITE(stm32_cyclic_node, NULL, NULL, NULL, NULL, NULL);
