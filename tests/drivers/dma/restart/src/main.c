/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Checks the DMA channel state machine around dma_stop(): a stopped channel must be
 * restartable with dma_reload() and dma_start() without another dma_config(), must
 * still deliver its completion callback, and must not deliver callbacks for a
 * transfer that was stopped.
 *
 * Each entry of the zephyr,user dmas property is a DMA controller under test: the
 * channel cell selects the channel, the slot cell the request of a peripheral that
 * never requests a transfer, used to keep a peripheral-to-memory transfer pending.
 *
 * The optional zephyr,user shared-irq-channels property lists two channels of the first
 * controller under test that share one interrupt line. Stopping or restarting one of them
 * must not lose the completion interrupt of the other.
 */

#include <limits.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/dma.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define TEST_NODE DT_PATH(zephyr_user)
#define XFER_SIZE 64U
#define BIG_SIZE  CONFIG_TEST_DMA_RESTART_BIG_SIZE
#define RACE_SIZE MIN(256U, BIG_SIZE)
#define CB_WAIT   K_MSEC(100)

#ifdef CONFIG_DCACHE_LINE_SIZE
#define BUF_ALIGN MAX(CONFIG_DCACHE_LINE_SIZE, 4)
#else
#define BUF_ALIGN 4
#endif

BUILD_ASSERT(BIG_SIZE % BUF_ALIGN == 0, "BIG_SIZE must be a multiple of the cache line");

struct dma_under_test {
	const struct device *dev;
	uint32_t channel;
	uint32_t idle_slot;
};

#define DMA_UNDER_TEST(idx, _)                                                                     \
	{                                                                                          \
		.dev = DEVICE_DT_GET(DT_DMAS_CTLR_BY_IDX(TEST_NODE, idx)),                         \
		.channel = DT_DMAS_CELL_BY_IDX(TEST_NODE, idx, channel),                           \
		.idle_slot = DT_PHA_BY_IDX_OR(TEST_NODE, dmas, idx, slot, 0),                      \
	}

static const struct dma_under_test duts[] = {
	LISTIFY(DT_PROP_LEN(TEST_NODE, dmas), DMA_UNDER_TEST, (,))
};

static __aligned(BUF_ALIGN) uint8_t tx_data[XFER_SIZE];
static __aligned(BUF_ALIGN) uint8_t rx_data[XFER_SIZE];
static __aligned(BUF_ALIGN) uint8_t big_src[BIG_SIZE];
static __aligned(BUF_ALIGN) uint8_t big_dst[BIG_SIZE];
/* Source of the transfer that is never requested */
static __aligned(BUF_ALIGN) uint32_t idle_periph_reg[BUF_ALIGN / sizeof(uint32_t)];

static struct dma_block_config blk;
static struct dma_config cfg;

static K_SEM_DEFINE(cb_sem, 0, 10);
static volatile int cb_count;
static volatile int cb_status;
static volatile uint8_t cb_big_last;

static void dma_cb(const struct device *dev, void *user_data, uint32_t channel, int status)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);
	ARG_UNUSED(channel);

	cb_count++;
	cb_status = status;
	sys_cache_data_invd_range(&big_dst[BIG_SIZE - BUF_ALIGN], BUF_ALIGN);
	cb_big_last = big_dst[BIG_SIZE - 1];
	k_sem_give(&cb_sem);
}

/* Make the buffers coherent before the DMA accesses them */
static void cache_before(const void *src, void *dst, size_t size)
{
	sys_cache_data_flush_range((void *)src, size);
	sys_cache_data_invd_range(dst, ROUND_UP(size, BUF_ALIGN));
}

/* Drop the lines the CPU may have speculatively fetched while the DMA was writing */
static void cache_after(void *dst, size_t size)
{
	sys_cache_data_invd_range(dst, ROUND_UP(size, BUF_ALIGN));
}

static int config_m2m_buf(const struct dma_under_test *t, uint8_t *src, uint8_t *dst,
			  uint32_t size)
{
	memset(&blk, 0, sizeof(blk));
	memset(&cfg, 0, sizeof(cfg));
	blk.source_address = (uintptr_t)src;
	blk.dest_address = (uintptr_t)dst;
	blk.block_size = size;
	cfg.channel_direction = MEMORY_TO_MEMORY;
	cfg.source_data_size = 1U;
	cfg.dest_data_size = 1U;
	cfg.source_burst_length = 1U;
	cfg.dest_burst_length = 1U;
	cfg.dma_callback = dma_cb;
	cfg.block_count = 1U;
	cfg.head_block = &blk;

	cache_before(src, dst, size);
	return dma_config(t->dev, t->channel, &cfg);
}

static int config_m2m(const struct dma_under_test *t)
{
	return config_m2m_buf(t, tx_data, rx_data, XFER_SIZE);
}

static int reload_m2m_buf(const struct dma_under_test *t, uint8_t *src, uint8_t *dst,
			  uint32_t size)
{
	cache_before(src, dst, size);
	return dma_reload(t->dev, t->channel, (uintptr_t)src, (uintptr_t)dst, size);
}

static int reload_m2m(const struct dma_under_test *t)
{
	return reload_m2m_buf(t, tx_data, rx_data, XFER_SIZE);
}

/* A peripheral-to-memory transfer whose request never comes: it stays pending */
static int config_idle_p2m(const struct dma_under_test *t)
{
	memset(&blk, 0, sizeof(blk));
	memset(&cfg, 0, sizeof(cfg));
	blk.source_address = (uintptr_t)idle_periph_reg;
	blk.dest_address = (uintptr_t)rx_data;
	blk.block_size = XFER_SIZE;
	blk.source_addr_adj = DMA_ADDR_ADJ_NO_CHANGE;
	blk.dest_addr_adj = DMA_ADDR_ADJ_INCREMENT;
	cfg.channel_direction = PERIPHERAL_TO_MEMORY;
	cfg.dma_slot = t->idle_slot;
	cfg.source_data_size = 1U;
	cfg.dest_data_size = 1U;
	cfg.source_burst_length = 1U;
	cfg.dest_burst_length = 1U;
	cfg.dma_callback = dma_cb;
	cfg.block_count = 1U;
	cfg.head_block = &blk;

	cache_before(idle_periph_reg, rx_data, XFER_SIZE);
	return dma_config(t->dev, t->channel, &cfg);
}

static bool all_zero(const uint8_t *buf, size_t size)
{
	for (size_t i = 0U; i < size; i++) {
		if (buf[i] != 0U) {
			return false;
		}
	}
	return true;
}

static void prepare(unsigned int seed)
{
	for (unsigned int i = 0U; i < XFER_SIZE; i++) {
		tx_data[i] = (uint8_t)(seed + i);
	}
	memset(rx_data, 0, sizeof(rx_data));
	k_sem_reset(&cb_sem);
	cb_count = 0;
	cb_status = INT_MAX;
}

static void prepare_big(unsigned int seed)
{
	for (unsigned int i = 0U; i < BIG_SIZE; i++) {
		big_src[i] = (uint8_t)(i * 7U + seed);
	}
	memset(big_dst, 0, sizeof(big_dst));
}

static void expect_complete(const char *what)
{
	zassert_ok(k_sem_take(&cb_sem, CB_WAIT), "%s: no completion callback", what);
	zassert_equal(cb_status, DMA_STATUS_COMPLETE, "%s: callback status %d", what, cb_status);
	cache_after(rx_data, XFER_SIZE);
	zassert_mem_equal(tx_data, rx_data, XFER_SIZE, "%s: data mismatch", what);
	k_msleep(2);
	zassert_equal(cb_count, 1, "%s: %d callbacks instead of 1", what, cb_count);
}

/* Reference: plain config and start */
static void config_start(const struct dma_under_test *t)
{
	prepare(1U);
	zassert_ok(config_m2m(t));
	zassert_ok(dma_start(t->dev, t->channel));
	expect_complete("config+start");
}

/* A completed transfer, not stopped, runs again after reload and start */
static void reload_without_stop(const struct dma_under_test *t)
{
	prepare(1U);
	zassert_ok(config_m2m(t));
	zassert_ok(dma_start(t->dev, t->channel));
	expect_complete("first");

	for (unsigned int i = 0U; i < 5U; i++) {
		prepare(10U + i);
		zassert_ok(reload_m2m(t));
		zassert_ok(dma_start(t->dev, t->channel));
		expect_complete("reload+start");
	}
}

/* A stopped channel restarts with reload and start, without dma_config() */
static void stop_reload_start(const struct dma_under_test *t)
{
	prepare(1U);
	zassert_ok(config_m2m(t));
	zassert_ok(dma_start(t->dev, t->channel));
	expect_complete("first");

	for (unsigned int i = 0U; i < 5U; i++) {
		zassert_ok(dma_stop(t->dev, t->channel));
		prepare(20U + i);
		zassert_ok(reload_m2m(t));
		zassert_ok(dma_start(t->dev, t->channel));
		expect_complete("stop+reload+start");
	}
}

/*
 * The same without an unconditional dma_start(). Drivers differ in whether dma_reload()
 * starts the transfer by itself; either is accepted, as long as the transfer completes
 * exactly once.
 */
static void stop_reload_only(const struct dma_under_test *t)
{
	prepare(1U);
	zassert_ok(config_m2m(t));
	zassert_ok(dma_start(t->dev, t->channel));
	expect_complete("first");

	zassert_ok(dma_stop(t->dev, t->channel));
	prepare(30U);
	zassert_ok(reload_m2m(t));
	k_msleep(20);
	if (cb_count == 0) {
		TC_PRINT("dma_reload() does not start the transfer\n");
		cache_after(rx_data, XFER_SIZE);
		zassert_true(all_zero(rx_data, XFER_SIZE),
			     "data moved although no completion was reported");
		zassert_ok(dma_start(t->dev, t->channel));
	} else {
		TC_PRINT("dma_reload() starts the transfer by itself\n");
	}
	expect_complete("stop+reload");
}

/* Stopping a finished channel, also twice, leaves it reconfigurable */
static void stop_then_config(const struct dma_under_test *t)
{
	prepare(1U);
	zassert_ok(config_m2m(t));
	zassert_ok(dma_start(t->dev, t->channel));
	expect_complete("first");

	zassert_ok(dma_stop(t->dev, t->channel));
	zassert_ok(dma_stop(t->dev, t->channel), "repeated stop");
	prepare(40U);
	zassert_ok(config_m2m(t), "config after stop");
	zassert_ok(dma_start(t->dev, t->channel));
	expect_complete("stop+config+start");
}

/* Stopping a pending transfer gives no callback, and the channel stays usable */
static void abort_pending(const struct dma_under_test *t)
{
	struct dma_status st;

	prepare(1U);
	zassert_ok(config_idle_p2m(t));
	zassert_ok(dma_start(t->dev, t->channel));
	k_msleep(5);
	zassert_equal(cb_count, 0, "callback without any DMA request (status %d)", cb_status);
	zassert_ok(dma_get_status(t->dev, t->channel, &st));
	zassert_true(st.busy, "pending transfer not reported busy");

	zassert_ok(dma_stop(t->dev, t->channel));
	k_msleep(5);
	zassert_equal(cb_count, 0, "callback after stop (status %d)", cb_status);
	zassert_ok(dma_get_status(t->dev, t->channel, &st));
	zassert_false(st.busy, "stopped channel still reported busy");

	/* Restart the pending transfer without config, and stop it again */
	zassert_ok(dma_reload(t->dev, t->channel, (uintptr_t)idle_periph_reg, (uintptr_t)rx_data,
			      XFER_SIZE));
	zassert_ok(dma_start(t->dev, t->channel));
	k_msleep(5);
	zassert_ok(dma_get_status(t->dev, t->channel, &st));
	zassert_true(st.busy, "restarted pending transfer not reported busy");
	zassert_ok(dma_stop(t->dev, t->channel));
	k_msleep(5);
	zassert_equal(cb_count, 0, "callback after second stop (status %d)", cb_status);

	prepare(50U);
	zassert_ok(config_m2m(t), "config after abort");
	zassert_ok(dma_start(t->dev, t->channel));
	expect_complete("abort+config+start");
}

/*
 * dma_stop() right after completion, before the completion interrupt is taken, must not
 * lead to an error callback or leave the channel unusable.
 */
static void stop_races_completion(const struct dma_under_test *t)
{
	unsigned int key;
	int start_ret, stop_ret;

	for (unsigned int i = 0U; i < 5U; i++) {
		prepare(60U + i);
		zassert_ok(config_m2m(t), "config in iteration %u", i);
		key = irq_lock();
		start_ret = dma_start(t->dev, t->channel);
		/* The transfer completes, its interrupt stays pending */
		k_busy_wait(200);
		stop_ret = dma_stop(t->dev, t->channel);
		irq_unlock(key);
		zassert_ok(start_ret, "start in iteration %u", i);
		zassert_ok(stop_ret, "stop in iteration %u", i);
		k_msleep(2);
		cache_after(rx_data, XFER_SIZE);
		zassert_mem_equal(tx_data, rx_data, XFER_SIZE, "data mismatch");
		zassert_true(cb_count == 0 || cb_status == DMA_STATUS_COMPLETE,
			     "error callback after stop: %d callback(s), status %d", cb_count,
			     cb_status);
	}

	prepare(70U);
	zassert_ok(config_m2m(t), "config after raced stop");
	zassert_ok(dma_start(t->dev, t->channel));
	expect_complete("raced stop+config+start");
}

/* Stopping a running transfer, then restarting with reload and start only */
static void abort_running_then_reload(const struct dma_under_test *t)
{
	struct dma_status st;
	unsigned int key;
	int start_ret, status_ret, stop_ret;

	for (unsigned int i = 0U; i < 3U; i++) {
		prepare(1U);
		zassert_ok(config_m2m_buf(t, big_src, big_dst, BIG_SIZE));

		key = irq_lock();
		start_ret = dma_start(t->dev, t->channel);
		status_ret = dma_get_status(t->dev, t->channel, &st);
		stop_ret = dma_stop(t->dev, t->channel);
		irq_unlock(key);
		zassert_ok(start_ret, "start in iteration %u", i);
		zassert_ok(status_ret, "get_status in iteration %u", i);
		zassert_ok(stop_ret, "stop in iteration %u", i);
		zassert_true(st.pending_length > 0, "transfer finished before it could be stopped");

		k_msleep(5);
		zassert_equal(cb_count, 0, "callback after abort (status %d)", cb_status);

		prepare(80U + i);
		zassert_ok(reload_m2m(t));
		zassert_ok(dma_start(t->dev, t->channel));
		expect_complete("abort+reload+start");
	}
}

enum stale_restart {
	STALE_STOP_RELOAD,
	STALE_STOP_CONFIG,
	STALE_RELOAD,
};

/*
 * Restart a longer transfer while the completion interrupt of a finished one is still
 * pending: that interrupt must not be reported for the new transfer.
 */
static void restart_before_stale_irq(const struct dma_under_test *t, enum stale_restart how)
{
	unsigned int key;
	int start_ret, stop_ret = 0, reload_ret = 0, config_ret = 0, restart_ret;

	prepare_big(3U + how);
	prepare(1U);
	zassert_ok(config_m2m(t));
	key = irq_lock();
	start_ret = dma_start(t->dev, t->channel);
	/* The first transfer completes, its interrupt stays pending */
	k_busy_wait(200);
	if (how != STALE_RELOAD) {
		stop_ret = dma_stop(t->dev, t->channel);
	}
	if (how == STALE_STOP_CONFIG) {
		config_ret = config_m2m_buf(t, big_src, big_dst, BIG_SIZE);
	} else {
		reload_ret = reload_m2m_buf(t, big_src, big_dst, BIG_SIZE);
	}
	restart_ret = dma_start(t->dev, t->channel);
	irq_unlock(key);
	zassert_ok(start_ret, "first start");
	zassert_ok(stop_ret, "stop");
	zassert_ok(config_ret, "config");
	zassert_ok(reload_ret, "reload");
	zassert_ok(restart_ret, "restart");

	zassert_ok(k_sem_take(&cb_sem, CB_WAIT), "no callback for the restarted transfer");
	zassert_equal(cb_status, DMA_STATUS_COMPLETE, "restarted transfer reported status %d",
		      cb_status);
	zassert_equal(cb_big_last, big_src[BIG_SIZE - 1],
		      "completion reported before the restarted transfer finished");
	k_msleep(5);
	zassert_equal(cb_count, 1, "%d callbacks instead of 1 (last status %d)", cb_count,
		      cb_status);
	cache_after(big_dst, BIG_SIZE);
	zassert_mem_equal(big_src, big_dst, BIG_SIZE, "data mismatch");
}

/* Stop the completed transfer, then reload and start */
static void restart_before_stale_irq_reload(const struct dma_under_test *t)
{
	restart_before_stale_irq(t, STALE_STOP_RELOAD);
}

/* Stop the completed transfer, then config and start */
static void reconfig_before_stale_irq(const struct dma_under_test *t)
{
	restart_before_stale_irq(t, STALE_STOP_CONFIG);
}

/* Reload and start the completed transfer without stopping it */
static void reload_before_stale_irq(const struct dma_under_test *t)
{
	restart_before_stale_irq(t, STALE_RELOAD);
}

/*
 * Stop transfers from thread context around the moment they complete, so that the
 * completion interrupt is raised while dma_stop() runs: no error may be reported for the
 * stopped transfer, and the channel must stay usable.
 */
static void stop_races_irq(const struct dma_under_test *t)
{
	unsigned int completed = 0U, errors = 0U, last_err = 0U;
	int last_status = 0;

	prepare_big(5U);
	for (unsigned int delay = 0U; delay < 32U; delay += 4U) {
		for (unsigned int size = 1U; size <= RACE_SIZE; size++) {
			prepare(1U);
			zassert_ok(config_m2m_buf(t, big_src, big_dst, size));
			zassert_ok(dma_start(t->dev, t->channel));
			for (volatile unsigned int j = 0U; j < delay; j++) {
			}
			zassert_ok(dma_stop(t->dev, t->channel));
			k_busy_wait(20);
			if (cb_count > 0 && cb_status != DMA_STATUS_COMPLETE) {
				errors++;
				last_err = size;
				last_status = cb_status;
			} else if (cb_count > 0) {
				completed++;
			}
		}
	}
	TC_PRINT("%u of %u transfers completed before they were stopped\n", completed,
		 8U * RACE_SIZE);
	zassert_equal(errors, 0U, "%u error callbacks, last at size %u with status %d", errors,
		      last_err, last_status);

	prepare(90U);
	zassert_ok(config_m2m(t), "config after raced stops");
	zassert_ok(dma_start(t->dev, t->channel));
	expect_complete("raced stops+config+start");
}

#if DT_NODE_HAS_PROP(TEST_NODE, shared_irq_channels)

#define SHARED_IRQ_DMA(idx)                                                                        \
	{                                                                                          \
		.dev = DEVICE_DT_GET(DT_DMAS_CTLR_BY_IDX(TEST_NODE, 0)),                           \
		.channel = DT_PROP_BY_IDX(TEST_NODE, shared_irq_channels, idx),                    \
	}

BUILD_ASSERT(DT_PROP_LEN(TEST_NODE, shared_irq_channels) == 2,
	     "shared-irq-channels must list two channels sharing one interrupt line");

static const struct dma_under_test shared_irq_duts[] = {SHARED_IRQ_DMA(0), SHARED_IRQ_DMA(1)};

static __aligned(BUF_ALIGN) uint8_t other_src[XFER_SIZE];
static __aligned(BUF_ALIGN) uint8_t other_dst[XFER_SIZE];
static struct dma_block_config other_blk;
static struct dma_config other_cfg;
static K_SEM_DEFINE(other_sem, 0, 10);
static volatile int other_count;
static volatile int other_status;

static void other_cb(const struct device *dev, void *user_data, uint32_t channel, int status)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);
	ARG_UNUSED(channel);

	other_count++;
	other_status = status;
	k_sem_give(&other_sem);
}

/* The channel that is stopped or restarted, with its own buffers and callback */
static int config_other(const struct dma_under_test *t, unsigned int seed)
{
	for (unsigned int i = 0U; i < XFER_SIZE; i++) {
		other_src[i] = (uint8_t)(seed + 3U * i);
	}
	memset(other_dst, 0, sizeof(other_dst));
	k_sem_reset(&other_sem);
	other_count = 0;
	other_status = INT_MAX;

	memset(&other_blk, 0, sizeof(other_blk));
	memset(&other_cfg, 0, sizeof(other_cfg));
	other_blk.source_address = (uintptr_t)other_src;
	other_blk.dest_address = (uintptr_t)other_dst;
	other_blk.block_size = XFER_SIZE;
	other_cfg.channel_direction = MEMORY_TO_MEMORY;
	other_cfg.source_data_size = 1U;
	other_cfg.dest_data_size = 1U;
	other_cfg.source_burst_length = 1U;
	other_cfg.dest_burst_length = 1U;
	other_cfg.dma_callback = other_cb;
	other_cfg.block_count = 1U;
	other_cfg.head_block = &other_blk;

	cache_before(other_src, other_dst, XFER_SIZE);
	return dma_config(t->dev, t->channel, &other_cfg);
}

/*
 * Both channels complete while interrupts are locked, so the shared line is pending
 * with the transfer complete flags of both set. Stopping or restarting the second
 * channel clears its flags and the pending state of the line, but the first channel
 * still holds the line asserted: its completion must be delivered after unlocking.
 */
static void shared_irq(bool restart)
{
	const struct dma_under_test *a = &shared_irq_duts[0];
	const struct dma_under_test *b = &shared_irq_duts[1];
	unsigned int key;
	int start_a_ret, start_b_ret, stop_ret = 0, reload_ret = 0;

	for (unsigned int i = 0U; i < 5U; i++) {
		prepare(100U + i);
		zassert_ok(config_m2m(a), "config in iteration %u", i);
		zassert_ok(config_other(b, 110U + i), "config in iteration %u", i);

		key = irq_lock();
		start_a_ret = dma_start(a->dev, a->channel);
		start_b_ret = dma_start(b->dev, b->channel);
		/* Both transfers complete, the shared interrupt stays pending */
		k_busy_wait(200);
		if (restart) {
			cache_before(other_src, other_dst, XFER_SIZE);
			reload_ret = dma_reload(b->dev, b->channel, (uintptr_t)other_src,
						(uintptr_t)other_dst, XFER_SIZE);
			if (reload_ret == 0) {
				reload_ret = dma_start(b->dev, b->channel);
			}
		} else {
			stop_ret = dma_stop(b->dev, b->channel);
		}
		irq_unlock(key);
		zassert_ok(start_a_ret, "start in iteration %u", i);
		zassert_ok(start_b_ret, "start in iteration %u", i);
		zassert_ok(stop_ret, "stop in iteration %u", i);
		zassert_ok(reload_ret, "reload in iteration %u", i);

		expect_complete("channel sharing the interrupt line");

		if (restart) {
			zassert_ok(k_sem_take(&other_sem, CB_WAIT),
				   "no callback for the restarted channel");
			zassert_equal(other_status, DMA_STATUS_COMPLETE,
				      "restarted channel reported status %d", other_status);
			k_msleep(2);
			zassert_equal(other_count, 1, "%d callbacks for the restarted channel",
				      other_count);
		} else {
			zassert_equal(other_count, 0,
				      "callback for the stopped channel (status %d)", other_status);
		}
		cache_after(other_dst, XFER_SIZE);
		zassert_mem_equal(other_src, other_dst, XFER_SIZE, "data mismatch");

		zassert_ok(dma_stop(a->dev, a->channel));
		zassert_ok(dma_stop(b->dev, b->channel));
	}
}

/* Stopping a channel keeps the completion of the other channel on the interrupt line */
ZTEST(dma_restart, test_shared_irq_stop)
{
	shared_irq(false);
}

/* Restarting a channel keeps the completion of the other channel on the interrupt line */
ZTEST(dma_restart, test_shared_irq_restart)
{
	shared_irq(true);
}

#endif /* DT_NODE_HAS_PROP(TEST_NODE, shared_irq_channels) */

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	ARRAY_FOR_EACH_PTR(duts, t) {
		(void)dma_stop(t->dev, t->channel);
	}
#if DT_NODE_HAS_PROP(TEST_NODE, shared_irq_channels)
	ARRAY_FOR_EACH_PTR(shared_irq_duts, t) {
		(void)dma_stop(t->dev, t->channel);
	}
#endif
	k_msleep(2);
}

/* One set of test cases per DMA controller under test */
#define DMA_RESTART_TEST(idx, name)                                                                \
	ZTEST(dma_restart, test_dma##idx##_##name)                                                 \
	{                                                                                          \
		name(&duts[idx]);                                                                  \
	}

#define DMA_RESTART_TESTS(idx, _)                                                                  \
	DMA_RESTART_TEST(idx, config_start)                                                        \
	DMA_RESTART_TEST(idx, reload_without_stop)                                                 \
	DMA_RESTART_TEST(idx, stop_reload_start)                                                   \
	DMA_RESTART_TEST(idx, stop_reload_only)                                                    \
	DMA_RESTART_TEST(idx, stop_then_config)                                                    \
	DMA_RESTART_TEST(idx, abort_pending)                                                       \
	DMA_RESTART_TEST(idx, stop_races_completion)                                               \
	DMA_RESTART_TEST(idx, abort_running_then_reload)                                           \
	DMA_RESTART_TEST(idx, restart_before_stale_irq_reload)                                     \
	DMA_RESTART_TEST(idx, reconfig_before_stale_irq)                                           \
	DMA_RESTART_TEST(idx, reload_before_stale_irq)                                             \
	DMA_RESTART_TEST(idx, stop_races_irq)

LISTIFY(DT_PROP_LEN(TEST_NODE, dmas), DMA_RESTART_TESTS, ())

ZTEST_SUITE(dma_restart, NULL, NULL, before, NULL, NULL);
