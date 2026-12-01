/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Analog Devices Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Streams through an I2S device that loops its data output back to its data
 * input, with I2S_OPT_LOOPBACK or a wire: a long continuous loopback, a TX
 * stream dropped while another thread writes, and device suspend/resume
 * cycles between loopback streams.
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define I2S_NODE DT_ALIAS(i2s_rxtx0)

#define WORD_SIZE      16U
#define CHANNELS       2U
#define FRAME_CLK_FREQ CONFIG_I2S_TEST_FRAME_CLK_FREQ
#define BLOCK_FRAMES   CONFIG_I2S_TEST_BLOCK_FRAMES
#define BLOCK_SIZE     (BLOCK_FRAMES * CHANNELS * sizeof(uint16_t))
#define TIMEOUT_MS     1000

/* Blocks queued before START */
#define PREFILL_BLOCKS 2U
#define TX_BLOCKS      CONFIG_I2S_TEST_TX_BLOCKS
/* Some drivers keep RX blocks besides the one the test holds */
#define RX_BLOCKS      (PREFILL_BLOCKS + 2U)

#define LONG_BLOCKS                                                                                \
	((uint32_t)DIV_ROUND_UP((uint64_t)FRAME_CLK_FREQ * CONFIG_I2S_TEST_STREAM_DURATION_MS /    \
					1000U,                                                     \
				BLOCK_FRAMES))
#define SHORT_BLOCKS   10U
#define SUSPEND_CYCLES 3U

#ifdef CONFIG_DCACHE_LINE_SIZE
#define SLAB_ALIGN MAX(32, CONFIG_DCACHE_LINE_SIZE)
#else
#define SLAB_ALIGN 32
#endif

K_MEM_SLAB_DEFINE_STATIC(tx_slab, ROUND_UP(BLOCK_SIZE, SLAB_ALIGN), TX_BLOCKS, SLAB_ALIGN);
K_MEM_SLAB_DEFINE_STATIC(rx_slab, ROUND_UP(BLOCK_SIZE, SLAB_ALIGN), RX_BLOCKS, SLAB_ALIGN);

static const struct device *const i2s_dev = DEVICE_DT_GET(I2S_NODE);

struct rx_check {
	/* Frames sent */
	uint32_t total;
	/* Frame expected next */
	uint32_t next;
	/* All-zero frames received before the first frame sent */
	uint32_t silent;
	/* Frames sent before the first one received */
	uint32_t missed;
	uint32_t errors;
	uint32_t bad_frame;
	uint16_t bad_left;
	uint16_t bad_right;
	bool synced;
};

/* Left sample of a frame; the first frame sent is never all zeros */
static uint16_t left_sample(uint32_t frame)
{
	return (uint16_t)(frame + 1U);
}

/* The right sample is the complement of the left one */
static void fill_block(uint16_t *block, uint32_t first_frame)
{
	for (uint32_t i = 0U; i < BLOCK_FRAMES; i++) {
		uint16_t left = left_sample(first_frame + i);

		block[CHANNELS * i] = left;
		block[CHANNELS * i + 1U] = (uint16_t)~left;
	}
}

static int write_block(uint32_t first_frame)
{
	void *block;
	int ret;

	ret = k_mem_slab_alloc(&tx_slab, &block, K_MSEC(TIMEOUT_MS));
	if (ret != 0) {
		return ret;
	}

	fill_block(block, first_frame);

	ret = i2s_write(i2s_dev, block, BLOCK_SIZE);
	if (ret != 0) {
		k_mem_slab_free(&tx_slab, block);
	}

	return ret;
}

/* Every frame after the first one received must be the next frame sent */
static void check_block(struct rx_check *chk, const uint16_t *block, size_t size)
{
	size_t frames = size / (CHANNELS * sizeof(uint16_t));

	for (size_t i = 0U; i < frames && chk->next < chk->total; i++) {
		uint16_t left = block[CHANNELS * i];
		uint16_t right = block[CHANNELS * i + 1U];

		if (!chk->synced) {
			if (left == 0U && right == 0U) {
				chk->silent++;
				continue;
			}
			chk->next = (uint16_t)(left - 1U);
			chk->missed = chk->next;
			chk->synced = true;
		}

		if (left != left_sample(chk->next) || right != (uint16_t)~left_sample(chk->next)) {
			if (chk->errors == 0U) {
				chk->bad_frame = chk->next;
				chk->bad_left = left;
				chk->bad_right = right;
			}
			chk->errors++;
		}
		chk->next++;
	}
}

static void configure_streams(enum i2s_dir dir)
{
	struct i2s_config cfg = {
		.word_size = WORD_SIZE,
		.channels = CHANNELS,
		.format = I2S_FMT_DATA_FORMAT_I2S,
		.options = I2S_OPT_FRAME_CLK_CONTROLLER | I2S_OPT_BIT_CLK_CONTROLLER |
			   (IS_ENABLED(CONFIG_I2S_TEST_USE_GPIO_LOOPBACK) ? 0U : I2S_OPT_LOOPBACK),
		.frame_clk_freq = FRAME_CLK_FREQ,
		.block_size = BLOCK_SIZE,
		.timeout = TIMEOUT_MS,
	};
	int ret;

	if (dir == I2S_DIR_TX || dir == I2S_DIR_BOTH) {
		cfg.mem_slab = &tx_slab;
		ret = i2s_configure(i2s_dev, I2S_DIR_TX, &cfg);
		zassert_ok(ret, "TX configure failed: %d", ret);
	}

	if (dir == I2S_DIR_RX || dir == I2S_DIR_BOTH) {
		cfg.mem_slab = &rx_slab;
		ret = i2s_configure(i2s_dev, I2S_DIR_RX, &cfg);
		zassert_ok(ret, "RX configure failed: %d", ret);
	}
}

/* Returns true if the driver started both streams with one trigger */
static bool start_both(void)
{
	int ret;

	ret = i2s_trigger(i2s_dev, I2S_DIR_BOTH, I2S_TRIGGER_START);
	if (ret != -ENOSYS) {
		zassert_ok(ret, "START failed: %d", ret);
		return true;
	}

	/* RX first, so that it receives the first frame sent */
	ret = i2s_trigger(i2s_dev, I2S_DIR_RX, I2S_TRIGGER_START);
	zassert_ok(ret, "RX START failed: %d", ret);
	ret = i2s_trigger(i2s_dev, I2S_DIR_TX, I2S_TRIGGER_START);
	zassert_ok(ret, "TX START failed: %d", ret);

	return false;
}

/* DROP is valid in every configured state, so this also works on idle streams */
static void drop_all(void)
{
	(void)i2s_trigger(i2s_dev, I2S_DIR_BOTH, I2S_TRIGGER_DROP);
	(void)i2s_trigger(i2s_dev, I2S_DIR_TX, I2S_TRIGGER_DROP);
	(void)i2s_trigger(i2s_dev, I2S_DIR_RX, I2S_TRIGGER_DROP);
}

/* A driver may return the blocks of a dropped or drained queue after the trigger returns */
static bool slab_all_free(struct k_mem_slab *slab)
{
	int64_t end = k_uptime_get() + TIMEOUT_MS;

	while (k_mem_slab_num_used_get(slab) != 0U) {
		if (k_uptime_get() > end) {
			return false;
		}
		k_msleep(1);
	}

	return true;
}

/* Every frame sent must come back once and in order, except for one block at the end */
static void stream_loopback(uint32_t blocks)
{
	struct rx_check chk = {.total = blocks * BLOCK_FRAMES};
	bool draining = false;
	uint32_t sent = 0U;
	bool both;
	int ret;

	configure_streams(I2S_DIR_BOTH);

	while (sent < MIN(PREFILL_BLOCKS, blocks)) {
		ret = write_block(sent * BLOCK_FRAMES);
		zassert_ok(ret, "TX prefill failed: %d", ret);
		sent++;
	}

	both = start_both();

	for (uint32_t received = 0U; received < blocks; received++) {
		void *block;
		size_t size;

		if (sent < blocks) {
			ret = write_block(sent * BLOCK_FRAMES);
			zassert_ok(ret, "TX block %u failed: %d", sent, ret);
			sent++;
		}

		if (sent == blocks && !draining) {
			ret = i2s_trigger(i2s_dev, both ? I2S_DIR_BOTH : I2S_DIR_TX,
					  I2S_TRIGGER_DRAIN);
			zassert_ok(ret, "DRAIN failed: %d", ret);
			draining = true;
		}

		ret = i2s_read(i2s_dev, &block, &size);
		zassert_ok(ret, "RX block %u of %u failed: %d", received, blocks, ret);
		check_block(&chk, block, size);
		k_mem_slab_free(&rx_slab, block);
	}

	drop_all();

	zassert_true(chk.synced, "only zeros received");
	zassert_true(chk.silent < BLOCK_FRAMES && chk.missed < BLOCK_FRAMES,
		     "RX started %u frames before TX and missed %u frames", chk.silent, chk.missed);
	zassert_equal(chk.errors, 0U,
		      "%u frames wrong, first frame %u: 0x%04x 0x%04x, expected 0x%04x 0x%04x",
		      chk.errors, chk.bad_frame, chk.bad_left, chk.bad_right,
		      left_sample(chk.bad_frame), (uint16_t)~left_sample(chk.bad_frame));
	zassert_true(chk.next + BLOCK_FRAMES >= chk.total, "received frames up to %u of %u",
		     chk.next, chk.total);
}

/* Writes blocks until told to stop. i2s_write() waits while the queue is full. */
static void producer(void *p1, void *p2, void *p3)
{
	const atomic_t *stop = p1;
	uint32_t frame = 0U;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (atomic_get(stop) == 0) {
		(void)write_block(frame);
		frame += BLOCK_FRAMES;
	}
}

/**
 * @brief Test a loopback stream that runs for CONFIG_I2S_TEST_STREAM_DURATION_MS
 *
 * - No frame is lost, repeated or shifted while the queues refill block by block.
 */
ZTEST(i2s_stream, test_long_stream)
{
	stream_loopback(LONG_BLOCKS);
}

/**
 * @brief Test DROP on a TX stream while another thread waits to write
 *
 * - DROP releases the waiting writer.
 * - Every TX block returns to the memory slab.
 * - The stream starts again and DRAIN returns every block.
 */
ZTEST(i2s_stream, test_tx_drop_while_writing)
{
	static K_THREAD_STACK_DEFINE(stack, 1024);
	static struct k_thread thread;
	atomic_t stop = ATOMIC_INIT(0);
	int ret_drop;
	int ret_join;
	int ret;

	configure_streams(I2S_DIR_TX);

	for (uint32_t i = 0U; i < PREFILL_BLOCKS; i++) {
		ret = write_block(i * BLOCK_FRAMES);
		zassert_ok(ret, "TX prefill failed: %d", ret);
	}

	ret = i2s_trigger(i2s_dev, I2S_DIR_TX, I2S_TRIGGER_START);
	zassert_ok(ret, "TX START failed: %d", ret);

	k_thread_create(&thread, stack, K_THREAD_STACK_SIZEOF(stack), producer, &stop, NULL, NULL,
			K_PRIO_PREEMPT(0), 0, K_NO_WAIT);

	/* Let the writer fill the queue and wait */
	k_msleep(100);

	/*
	 * DROP stops the stream, so only DROP can release the writer before its
	 * write timeout. The writer stops after that write.
	 */
	atomic_set(&stop, 1);
	ret_drop = i2s_trigger(i2s_dev, I2S_DIR_TX, I2S_TRIGGER_DROP);
	ret_join = k_thread_join(&thread, K_MSEC(TIMEOUT_MS / 2));
	if (ret_join != 0) {
		k_thread_abort(&thread);
	}

	zassert_ok(ret_drop, "TX DROP failed: %d", ret_drop);
	zassert_ok(ret_join, "the writer still waits after DROP");

	/* Discard the block the writer queued after the DROP */
	ret = i2s_trigger(i2s_dev, I2S_DIR_TX, I2S_TRIGGER_DROP);
	zassert_ok(ret, "TX DROP in READY failed: %d", ret);
	zassert_true(slab_all_free(&tx_slab), "%u TX blocks not returned after DROP",
		     k_mem_slab_num_used_get(&tx_slab));

	for (uint32_t i = 0U; i < PREFILL_BLOCKS; i++) {
		ret = write_block(i * BLOCK_FRAMES);
		zassert_ok(ret, "TX write after DROP failed: %d", ret);
	}

	ret = i2s_trigger(i2s_dev, I2S_DIR_TX, I2S_TRIGGER_START);
	zassert_ok(ret, "TX START after DROP failed: %d", ret);
	ret = i2s_trigger(i2s_dev, I2S_DIR_TX, I2S_TRIGGER_DRAIN);
	zassert_ok(ret, "TX DRAIN failed: %d", ret);
	zassert_true(slab_all_free(&tx_slab), "%u TX blocks not returned after DRAIN",
		     k_mem_slab_num_used_get(&tx_slab));
}

/**
 * @brief Test device suspend and resume between loopback streams
 *
 * - SUSPEND and RESUME succeed while the streams are idle.
 * - After RESUME, the streams can be configured again and loop data back.
 */
ZTEST(i2s_stream, test_suspend_resume)
{
	int ret;

	for (uint32_t i = 0U; i < SUSPEND_CYCLES; i++) {
		stream_loopback(SHORT_BLOCKS);

		ret = pm_device_action_run(i2s_dev, PM_DEVICE_ACTION_SUSPEND);
		if (ret == -ENOSYS) {
			ztest_test_skip();
		}
		zassert_ok(ret, "SUSPEND %u failed: %d", i, ret);

		ret = pm_device_action_run(i2s_dev, PM_DEVICE_ACTION_RESUME);
		zassert_ok(ret, "RESUME %u failed: %d", i, ret);
	}

	stream_loopback(SHORT_BLOCKS);
}

static void *setup(void)
{
	zassert_true(device_is_ready(i2s_dev), "%s is not ready", i2s_dev->name);

	return NULL;
}

static void before(void *fixture)
{
	/* A zero frame clock frequency returns a stream to NOT_READY */
	struct i2s_config cfg = {0};

	ARG_UNUSED(fixture);

	(void)i2s_configure(i2s_dev, I2S_DIR_TX, &cfg);
	(void)i2s_configure(i2s_dev, I2S_DIR_RX, &cfg);
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	drop_all();
}

ZTEST_SUITE(i2s_stream, NULL, setup, before, after, NULL);
