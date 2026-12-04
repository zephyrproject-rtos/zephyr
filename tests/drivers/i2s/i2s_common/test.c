/*
 * SPDX-FileCopyrightText: Copyright 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>

#include "test_buf.h"

#define TEST_BUF_POOL_COUNT 4
#define TEST_BUF_POOL_SIZE 64

TEST_BUF_POOL_DEFINE(test_pool, TEST_BUF_POOL_COUNT, TEST_BUF_POOL_SIZE);

ZTEST_SUITE(test_buf, NULL, NULL, NULL, NULL, NULL);

ZTEST(test_buf, test_tx)
{
	size_t buf_len;
	uint8_t *tx_bufs[TEST_BUF_POOL_COUNT];
	uint8_t tx_copy[TEST_BUF_POOL_SIZE];

	for (size_t round = 0; round < 2; round++) {
		for (size_t i = 0; i < TEST_BUF_POOL_COUNT; i++) {
			buf_len = (i % 2 == 0) ? (TEST_BUF_POOL_SIZE / 2) : TEST_BUF_POOL_SIZE;
			test_buf_pool_push_tx(&test_pool, &tx_bufs[i], buf_len);
		}

		for (size_t i = 0; i < TEST_BUF_POOL_COUNT; i++) {
			buf_len = (i % 2 == 0) ? (TEST_BUF_POOL_SIZE / 2) : TEST_BUF_POOL_SIZE;
			memcpy(tx_copy, tx_bufs[i], buf_len);
			test_buf_pool_pop_tx(&test_pool, tx_copy, buf_len);
		}
	}
}

ZTEST(test_buf, test_tx_drop)
{
	size_t buf_len;
	uint8_t *tx_buf;

	for (size_t round = 0; round < 2; round++) {
		for (size_t i = 0; i < TEST_BUF_POOL_COUNT; i++) {
			buf_len = (i % 2 == 0) ? (TEST_BUF_POOL_SIZE / 2) : TEST_BUF_POOL_SIZE;
			test_buf_pool_push_tx(&test_pool, &tx_buf, buf_len);
		}

		for (size_t i = 0; i < TEST_BUF_POOL_COUNT; i++) {
			test_buf_pool_drop_tx(&test_pool);
		}
	}
}

ZTEST(test_buf, test_rx_drop)
{
	size_t buf_len;
	uint8_t *rx_buf;

	for (size_t round = 0; round < 2; round++) {
		for (size_t i = 0; i < TEST_BUF_POOL_COUNT; i++) {
			buf_len = (i % 2 == 0) ? (TEST_BUF_POOL_SIZE / 2) : TEST_BUF_POOL_SIZE;
			test_buf_pool_push_rx(&test_pool, &rx_buf, buf_len);
		}

		for (size_t i = 0; i < TEST_BUF_POOL_COUNT; i++) {
			test_buf_pool_drop_rx(&test_pool);
		}
	}
}

ZTEST(test_buf, test_rx)
{
	size_t buf_len;
	uint8_t *rx_bufs[TEST_BUF_POOL_COUNT];

	for (size_t round = 0; round < 2; round++) {
		for (size_t i = 0; i < TEST_BUF_POOL_COUNT; i++) {
			buf_len = (i % 2 == 0) ? (TEST_BUF_POOL_SIZE / 2) : TEST_BUF_POOL_SIZE;
			test_buf_pool_push_rx(&test_pool, &rx_bufs[i], buf_len);
		}

		for (size_t i = 0; i < TEST_BUF_POOL_COUNT; i++) {
			buf_len = (i % 2 == 0) ? (TEST_BUF_POOL_SIZE / 2) : TEST_BUF_POOL_SIZE;
			test_buf_pool_fill_rx(&test_pool, rx_bufs[i], buf_len);
			test_buf_pool_pop_rx(&test_pool);
		}
	}
}

ZTEST_EXPECT_FAIL(test_buf, test_tx_data_corrupted);
ZTEST(test_buf, test_tx_data_corrupted)
{
	uint8_t *tx_buf;
	uint8_t tx_copy[TEST_BUF_POOL_SIZE];

	test_buf_pool_push_tx(&test_pool, &tx_buf, TEST_BUF_POOL_SIZE);
	memcpy(tx_copy, tx_buf, TEST_BUF_POOL_SIZE);
	tx_copy[0] ^= 0xFF;
	test_buf_pool_pop_tx(&test_pool, tx_copy, TEST_BUF_POOL_SIZE);
}

ZTEST_EXPECT_FAIL(test_buf, test_tx_buf_modified);
ZTEST(test_buf, test_tx_buf_modified)
{
	uint8_t *tx_buf;
	uint8_t tx_copy[TEST_BUF_POOL_SIZE];

	test_buf_pool_push_tx(&test_pool, &tx_buf, TEST_BUF_POOL_SIZE);
	memcpy(tx_copy, tx_buf, TEST_BUF_POOL_SIZE);
	tx_buf[0] ^= 0xFF;
	test_buf_pool_pop_tx(&test_pool, tx_copy, TEST_BUF_POOL_SIZE);
}

ZTEST_EXPECT_FAIL(test_buf, test_rx_data_corrupted);
ZTEST(test_buf, test_rx_data_corrupted)
{
	uint8_t *rx_buf;

	test_buf_pool_push_rx(&test_pool, &rx_buf, TEST_BUF_POOL_SIZE);
	test_buf_pool_fill_rx(&test_pool, rx_buf, TEST_BUF_POOL_SIZE);
	rx_buf[0] ^= 0xFF;
	test_buf_pool_pop_rx(&test_pool);
}

ZTEST_EXPECT_FAIL(test_buf, test_unused_buf_modified_before_push);
ZTEST(test_buf, test_unused_buf_modified_before_push)
{
	uint8_t *tx_buf;

	test_pool.bufs[0] ^= 0xFF;
	test_buf_pool_push_tx(&test_pool, &tx_buf, TEST_BUF_POOL_SIZE);
}

ZTEST_EXPECT_FAIL(test_buf, test_unused_buf_modified_after_pop);
ZTEST(test_buf, test_unused_buf_modified_after_pop)
{
	uint8_t *rx_buf;
	uint8_t *next_rx_buf;

	test_buf_pool_push_rx(&test_pool, &rx_buf, TEST_BUF_POOL_SIZE);
	test_buf_pool_fill_rx(&test_pool, rx_buf, TEST_BUF_POOL_SIZE);
	test_buf_pool_pop_rx(&test_pool);

	/* Simulate a stale driver pointer writing to the buffer after it was freed */
	rx_buf[0] ^= 0xFF;
	test_buf_pool_push_rx(&test_pool, &next_rx_buf, TEST_BUF_POOL_SIZE);
}

ZTEST_EXPECT_FAIL(test_buf, test_active_buf_tail_modified);
ZTEST(test_buf, test_active_buf_tail_modified)
{
	uint8_t *rx_buf;
	size_t buf_len;

	buf_len = TEST_BUF_POOL_SIZE / 2;
	test_buf_pool_push_rx(&test_pool, &rx_buf, buf_len);
	test_buf_pool_fill_rx(&test_pool, rx_buf, buf_len);

	/* Simulate a buffer overrun writing past buf_len */
	rx_buf[buf_len] ^= 0xFF;
	test_buf_pool_pop_rx(&test_pool);
}

ZTEST_EXPECT_FAIL(test_buf, test_pool_overflow);
ZTEST(test_buf, test_pool_overflow)
{
	uint8_t *tx_buf;

	for (size_t i = 0; i < (TEST_BUF_POOL_COUNT + 1); i++) {
		test_buf_pool_push_tx(&test_pool, &tx_buf, TEST_BUF_POOL_SIZE);
	}
}

ZTEST_EXPECT_FAIL(test_buf, test_pool_underflow);
ZTEST(test_buf, test_pool_underflow)
{
	test_buf_pool_pop_rx(&test_pool);
}
