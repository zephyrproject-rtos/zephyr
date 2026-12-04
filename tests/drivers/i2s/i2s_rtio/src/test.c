/*
 * SPDX-FileCopyrightText: Copyright 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/i2s.h>
#include <zephyr/kernel.h>
#include <zephyr/rtio/rtio.h>
#include <zephyr/sys/ringq.h>
#include <zephyr/ztest.h>

#include "test_buf.h"

#define TEST_I2S_TXRX_NODE DT_ALIAS(test_i2s_txrx)
#define TEST_I2S_RX_NODE DT_ALIAS(test_i2s_rx)
#define TEST_I2S_TX_NODE DT_ALIAS(test_i2s_tx)

#define TEST_TRANSCEIVE DT_NODE_EXISTS(TEST_I2S_TXRX_NODE)

#if TEST_TRANSCEIVE == 0
BUILD_ASSERT(DT_NODE_EXISTS(TEST_I2S_RX_NODE));
BUILD_ASSERT(DT_NODE_EXISTS(TEST_I2S_TX_NODE));
BUILD_ASSERT(DT_SAME_NODE(TEST_I2S_RX_NODE, TEST_I2S_TX_NODE) == 0);
#endif

#define TEST_TIMEOUT K_MSEC(20)

#define TEST_MAX_BUF_SIZE 1024
#define TEST_MAX_BUF_COUNT 8
#define TEST_SQE_COUNT TEST_MAX_BUF_COUNT + 1
#define TEST_CQE_COUNT TEST_MAX_BUF_COUNT
#define TEST_STREAM_COUNT 256

#define TEST_CONTROLLER_OPTIONS \
	(I2S_OPT_FRAME_CLK_CONTROLLER | I2S_OPT_BIT_CLK_CONTROLLER | I2S_OPT_BIT_CLK_GATED)

#define TEST_TARGET_OPTIONS \
	(I2S_OPT_FRAME_CLK_TARGET | I2S_OPT_BIT_CLK_TARGET)

struct test_config {
	/* I2S iodev configuration */
	uint8_t word_size;
	uint8_t channels;
	i2s_fmt_t format;
	uint32_t frame_clk_freq;
	/* Buffer configuration */
	size_t buf_lengths[TEST_MAX_BUF_COUNT];
	size_t buf_count;
	size_t preload_count;
};

struct test_sqe_handle {
#if TEST_TRANSCEIVE
	rtio_sqe_handle_t txrx;
#else
	rtio_sqe_handle_t rx;
	rtio_sqe_handle_t tx;
#endif
};

SYS_RINGQ_DEFINE_STATIC(test_handle_ringq, sizeof(struct test_sqe_handle), TEST_SQE_COUNT);

TEST_BUF_POOL_DEFINE(test_rx_buf_pool, TEST_MAX_BUF_COUNT, TEST_MAX_BUF_SIZE);
TEST_BUF_POOL_DEFINE(test_tx_buf_pool, TEST_MAX_BUF_COUNT, TEST_MAX_BUF_SIZE);

#if TEST_TRANSCEIVE
RTIO_DEFINE(test_txrx_rtio, TEST_SQE_COUNT, TEST_CQE_COUNT);
I2S_DT_IODEV_DEFINE(test_txrx_iodev, TEST_I2S_TXRX_NODE);
#else
RTIO_DEFINE(test_rx_rtio, TEST_SQE_COUNT, TEST_CQE_COUNT);
RTIO_DEFINE(test_tx_rtio, TEST_SQE_COUNT, TEST_CQE_COUNT);
I2S_DT_IODEV_DEFINE(test_rx_iodev, TEST_I2S_RX_NODE);
I2S_DT_IODEV_DEFINE(test_tx_iodev, TEST_I2S_TX_NODE);
#endif

ZTEST_DEFINE_PARAM_VALUES(
	test_configs,
	struct test_config,
	{
		.word_size = 16,
		.channels = 2,
		.format = I2S_FMT_DATA_FORMAT_I2S,
		.frame_clk_freq = 44100,
		.buf_lengths = {1024, 1024, 1024, 1024, 1024, 1024, 1024, 1024},
		.buf_count = 8,
		.preload_count = 6,
	}
);

#if TEST_TRANSCEIVE == 0
static void test_prep_tx_delay(void)
{
	struct rtio_sqe *sqe;

	sqe = rtio_sqe_acquire(&test_tx_rtio);
	zassert_not_null(sqe);

	rtio_sqe_prep_delay(sqe, TEST_TIMEOUT, NULL);
	sqe->flags |= RTIO_SQE_CHAINED | RTIO_SQE_NO_RESPONSE;
}
#endif

static void test_submit_submissions(void)
{
#if TEST_TRANSCEIVE
	rtio_submit(&test_txrx_rtio, 0);
#else
	rtio_submit(&test_rx_rtio, 0);
	rtio_submit(&test_tx_rtio, 0);
#endif
}

static void test_prep_submission(size_t buf_size)
{
	struct rtio_sqe *sqe;
	uint8_t *tx_buf;
	uint8_t *rx_buf;
	struct test_sqe_handle handle;

	test_buf_pool_push_tx(&test_tx_buf_pool, &tx_buf, buf_size);
	test_buf_pool_push_rx(&test_rx_buf_pool, &rx_buf, buf_size);

#if TEST_TRANSCEIVE
	sqe = rtio_sqe_acquire(&test_txrx_rtio);
	zassert_not_null(sqe);

	rtio_sqe_prep_transceive(sqe,
				 &test_txrx_iodev,
				 RTIO_PRIO_NORM,
				 tx_buf,
				 rx_buf,
				 buf_size,
				 NULL);

	handle.txrx = rtio_sqe_handle(&test_txrx_rtio, sqe);
#else
	sqe = rtio_sqe_acquire(&test_rx_rtio);
	zassert_not_null(sqe);

	rtio_sqe_prep_read(sqe,
			   &test_rx_iodev,
			   RTIO_PRIO_NORM,
			   rx_buf,
			   buf_size,
			   NULL);

	handle.rx = rtio_sqe_handle(&test_rx_rtio, sqe);

	sqe = rtio_sqe_acquire(&test_tx_rtio);
	zassert_not_null(sqe);

	rtio_sqe_prep_write(sqe,
			    &test_tx_iodev,
			    RTIO_PRIO_NORM,
			    tx_buf,
			    buf_size,
			    NULL);

	handle.tx = rtio_sqe_handle(&test_tx_rtio, sqe);
#endif

	zassert_ok(sys_ringq_put(&test_handle_ringq, &handle));
}

static bool test_submission_handle_empty(void)
{
	return sys_ringq_empty(&test_handle_ringq);
}

static void test_pop_submission_handle(struct test_sqe_handle *handle)
{
	zassert_ok(sys_ringq_get(&test_handle_ringq, handle));
}

static void test_drop_submission_handle(void)
{
	struct test_sqe_handle unused_handle;

	test_pop_submission_handle(&unused_handle);
}

static void test_consume_completion(void)
{
	struct rtio_cqe *cqe;

#if TEST_TRANSCEIVE
	cqe = rtio_cqe_consume_block(&test_txrx_rtio);
	zassert_not_null(cqe);
	zassert_ok(cqe->result);
	rtio_cqe_release(&test_txrx_rtio, cqe);
#else
	cqe = rtio_cqe_consume_block(&test_tx_rtio);
	zassert_not_null(cqe);
	zassert_ok(cqe->result);
	rtio_cqe_release(&test_tx_rtio, cqe);

	cqe = rtio_cqe_consume_block(&test_rx_rtio);
	zassert_not_null(cqe);
	zassert_ok(cqe->result);
	rtio_cqe_release(&test_rx_rtio, cqe);
#endif

	test_buf_pool_drop_tx(&test_tx_buf_pool);
	test_buf_pool_pop_rx(&test_rx_buf_pool);
	test_drop_submission_handle();
}

static void test_assert_valid_cancel_result(int result)
{
	zassert_true(result == 0 || result == -ECANCELED, "invalid cancel result %d", result);
}

static void test_cancel_submission(const struct test_sqe_handle *handle)
{
	struct rtio_cqe *cqe;

#if TEST_TRANSCEIVE
	rtio_sqe_cancel(&test_txrx_rtio, handle->txrx);
	cqe = rtio_cqe_consume_block(&test_txrx_rtio);
	zassert_not_null(cqe);
	test_assert_valid_cancel_result(cqe->result);
	rtio_cqe_release(&test_txrx_rtio, cqe);
#else
	rtio_sqe_cancel(&test_rx_rtio, handle->rx);
	cqe = rtio_cqe_consume_block(&test_rx_rtio);
	zassert_not_null(cqe);
	test_assert_valid_cancel_result(cqe->result);

	rtio_cqe_release(&test_rx_rtio, cqe);

	rtio_sqe_cancel(&test_tx_rtio, handle->tx);
	cqe = rtio_cqe_consume_block(&test_tx_rtio);
	zassert_not_null(cqe);
	test_assert_valid_cancel_result(cqe->result);
	rtio_cqe_release(&test_tx_rtio, cqe);
#endif

	test_buf_pool_drop_tx(&test_tx_buf_pool);
	test_buf_pool_drop_rx(&test_rx_buf_pool);
}

static void test_start_stream(const struct test_config *config)
{
	for (size_t i = 0; i < config->preload_count - 1; i++) {
		test_prep_submission(config->buf_lengths[i]);
	}

#if TEST_TRANSCEIVE == 0
	test_prep_tx_delay();
#endif

	for (size_t i = config->preload_count - 1; i < config->buf_count; i++) {
		test_prep_submission(config->buf_lengths[i]);
	}

	test_submit_submissions();
}

static void test_verify_no_completion(void)
{
#if TEST_TRANSCEIVE
	zassert_is_null(rtio_cqe_consume(&test_txrx_rtio));
#else
	zassert_is_null(rtio_cqe_consume(&test_rx_rtio));
	zassert_is_null(rtio_cqe_consume(&test_tx_rtio));
#endif
}

static void *test_setup(void)
{
#if TEST_TRANSCEIVE
	zassert_true(i2s_is_ready_iodev(&test_txrx_iodev));
#else
	zassert_true(i2s_is_ready_iodev(&test_rx_iodev));
	zassert_true(i2s_is_ready_iodev(&test_tx_iodev));
#endif
	return NULL;
}

static void test_before(void *f)
{
	const struct test_config *config = ZTEST_GET_PARAM_PTR(struct test_config);
	struct i2s_iodev_config iodev_config;

	ARG_UNUSED(f);
	zassert_not_null(config);

	iodev_config.word_size = config->word_size;
	iodev_config.channels = config->channels;
	iodev_config.format = config->format;
	iodev_config.options = TEST_CONTROLLER_OPTIONS;
	iodev_config.frame_clk_freq = config->frame_clk_freq;
	iodev_config.preload_count = config->preload_count;

#if TEST_TRANSCEIVE
	zassert_ok(i2s_configure_iodev(&test_txrx_iodev, &iodev_config));
#else
	zassert_ok(i2s_configure_iodev(&test_tx_iodev, &iodev_config));
	iodev_config.options = TEST_TARGET_OPTIONS;
	zassert_ok(i2s_configure_iodev(&test_rx_iodev, &iodev_config));
#endif
}

static void test_after(void *f)
{
	struct test_sqe_handle handle;

	ARG_UNUSED(f);

	while (sys_ringq_get(&test_handle_ringq, &handle) == 0) {
		test_cancel_submission(&handle);
	}
}

ZTEST_SUITE(i2s_rtio, NULL, test_setup, test_before, test_after, NULL);

ZTEST_P(i2s_rtio, test_preload)
{
	const struct test_config *config = ZTEST_GET_PARAM_PTR(struct test_config);

	/* Submit preload_count - 1 submissions and verify stream has not started */
	for (size_t i = 0; i < config->preload_count - 1; i++) {
		test_prep_submission(config->buf_lengths[i]);
	}

	test_submit_submissions();
	k_sleep(TEST_TIMEOUT);
	test_verify_no_completion();

#if TEST_TRANSCEIVE == 0
	test_prep_tx_delay();
#endif

	/* Submit the preload_count-th submission to start the stream */
	test_prep_submission(config->buf_lengths[config->preload_count - 1]);
	test_submit_submissions();

	for (size_t i = 0; i < config->buf_count; i++) {
		test_consume_completion();

		if (i < config->buf_count - config->preload_count) {
			test_prep_submission(config->buf_lengths[i + config->preload_count]);
			test_submit_submissions();
		}
	}

	test_verify_no_completion();
}

ZTEST_P(i2s_rtio, test_stream)
{
	const struct test_config *config = ZTEST_GET_PARAM_PTR(struct test_config);

	test_start_stream(config);

	for (size_t i = 0; i < TEST_STREAM_COUNT; i++) {
		test_consume_completion();
		test_prep_submission(config->buf_lengths[i % config->buf_count]);
		test_submit_submissions();
	}

	for (size_t i = 0; i < config->buf_count; i++) {
		test_consume_completion();
	}
}

ZTEST_P(i2s_rtio, test_cancel_no_start)
{
	const struct test_config *config = ZTEST_GET_PARAM_PTR(struct test_config);
	size_t pending_count = config->preload_count - 1;
	struct test_sqe_handle handle;

	/* Queue up preload_count - 1 submissions in the IO queue without starting the stream */
	for (size_t i = 0; i < pending_count; i++) {
		test_prep_submission(config->buf_lengths[i]);
	}

	test_submit_submissions();
	k_sleep(TEST_TIMEOUT);
	test_verify_no_completion();

	/* Cancel the first submission in the IO queue */
	test_pop_submission_handle(&handle);
	test_cancel_submission(&handle);
	test_verify_no_completion();

	/*
	 * Submit one more submission. Since one submission was cancelled, preload_count is still
	 * not reached and the stream must not start.
	 */
	test_prep_submission(config->buf_lengths[pending_count]);
	test_submit_submissions();

	k_sleep(TEST_TIMEOUT);
	test_verify_no_completion();
}

ZTEST_P(i2s_rtio, test_cancel_mid_stream)
{
	const struct test_config *config = ZTEST_GET_PARAM_PTR(struct test_config);
	struct test_sqe_handle handle;

	test_start_stream(config);

	/* Wait for first completion */
	test_consume_completion();

	/* Cancel remaining submissions */
	while (!test_submission_handle_empty()) {
		test_pop_submission_handle(&handle);
		test_cancel_submission(&handle);
	}
}

ZTEST_INSTANTIATE_TEST_SUITE_P(test_configs, i2s_rtio, test_preload, test_configs);
ZTEST_INSTANTIATE_TEST_SUITE_P(test_configs, i2s_rtio, test_stream, test_configs);
ZTEST_INSTANTIATE_TEST_SUITE_P(test_configs, i2s_rtio, test_cancel_no_start, test_configs);
ZTEST_INSTANTIATE_TEST_SUITE_P(test_configs, i2s_rtio, test_cancel_mid_stream, test_configs);
