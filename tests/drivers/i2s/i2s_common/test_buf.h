/*
 * SPDX-FileCopyrightText: Copyright 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * The test buf pool allocates, sets up, tracks and validates streamed byte buffers. The buf pool
 * supports RX streams, TX streams, and TXRX streams. The lifetimes of the buffers in these
 * usecases follow:
 *
 * rx:
 *   - rx buffer is allocated using @ref test_buf_pool_push_rx
 *   - rx buffer is passed to device for rx
 *   - rx buffer is filled with pseudo random data using @ref test_buf_pool_fill_rx
 *   - rx buffer is validated and freed using @ref test_buf_pool_pop_rx
 *
 * tx:
 *   - tx buffer is allocated and filled with pseudo random data using @ref test_buf_pool_push_tx
 *   - tx buffer is passed to device for tx
 *   - tx buffer is validated and freed using @ref test_buf_pool_pop_tx
 *
 * txrx:
 *   - tx buffer is allocated and filled with pseudo random data using @ref test_buf_pool_push_tx
 *   - rx buffer is allocated using @ref test_buf_pool_push_rx
 *   - tx and rx buffers are passed to device for txrx
 *   - rx buffer is filled with pseudo random data using @ref test_buf_pool_fill_rx
 *   - tx buffer is validated and freed using @ref test_buf_pool_pop_tx
 *   - rx buffer is validated and freed using @ref test_buf_pool_pop_rx
 *
 * These cases require a fake device to fill the rx buffers, and validate the tx buffers. For a
 * real device configured to loop back tx data to rx buffers, the following usecase applies:
 *
 * txrx:
 *   - tx buffer is allocated and filled with pseudo random data using @ref test_buf_pool_push_tx
 *   - rx buffer is allocated using @ref test_buf_pool_push_rx
 *   - tx and rx buffers are passed to device for txrx
 *   - tx buffer is freed using @ref test_buf_pool_drop_tx
 *   - rx buffer is validated and freed using @ref test_buf_pool_pop_rx
 */

#ifndef ZEPHYR_TESTS_DRIVERS_I2S_COMMON_TEST_BUF_H_
#define ZEPHYR_TESTS_DRIVERS_I2S_COMMON_TEST_BUF_H_

#include <zephyr/kernel.h>

struct test_buf_pool {
	uint8_t *bufs;
	uint16_t *lengths;
	uint16_t buf_count;
	uint16_t buf_size;
	uint16_t head_it;
	uint32_t head_prng_state;
	uint16_t tail_it;
	uint32_t tail_prng_state;
};

/**
 * @brief Reset the buffer pool
 *
 * @param buf_pool Buffer pool to reset
 */
void test_buf_pool_reset(struct test_buf_pool *buf_pool);

/**
 * @brief Allocate the next buffer to be transmitted and prepare with data
 *
 * Allocate a buffer prepared with pseudo random data, to be validated and freed with
 * @ref test_buf_pool_pop_tx, in the order it was allocated.
 *
 * @param buf_pool Buffer pool
 * @param buf Pointer to store the allocated buffer address
 * @param buf_len Length of the buffer to prepare in bytes
 */
void test_buf_pool_push_tx(struct test_buf_pool *buf_pool,
			   uint8_t **buf,
			   size_t buf_len);

/**
 * @brief Validate the oldest transmitted data and free the oldest buffer
 *
 * @param buf_pool Buffer pool
 * @param buf Transmitted data to validate
 * @param buf_len Length of the transmitted data in bytes
 */
void test_buf_pool_pop_tx(struct test_buf_pool *buf_pool,
			  const uint8_t *buf,
			  size_t buf_len);

/**
 * @brief Free the oldest transmit buffer without validating transmitted data
 *
 * @param buf_pool Buffer pool
 */
void test_buf_pool_drop_tx(struct test_buf_pool *buf_pool);

/**
 * @brief Allocate the next buffer to be received into
 *
 * @param buf_pool Buffer pool
 * @param buf Pointer to store the allocated buffer address
 * @param buf_len Length of the buffer to allocate in bytes
 */
void test_buf_pool_push_rx(struct test_buf_pool *buf_pool,
			   uint8_t **buf,
			   size_t buf_len);

/**
 * @brief Fill a buffer with the next data to be received
 *
 * @param buf_pool Buffer pool
 * @param buf Buffer to fill with pseudo random receive data
 * @param buf_len Length of the buffer to fill in bytes
 */
void test_buf_pool_fill_rx(struct test_buf_pool *buf_pool,
			   uint8_t *buf,
			   size_t buf_len);

/**
 * @brief Validate the oldest receive buffer data and free it
 *
 * @param buf_pool Buffer pool
 */
void test_buf_pool_pop_rx(struct test_buf_pool *buf_pool);

/**
 * @brief Free the oldest receive buffer without validating received data
 *
 * @param buf_pool Buffer pool
 */
void test_buf_pool_drop_rx(struct test_buf_pool *buf_pool);

/**
 * @brief Statically define a test buffer pool
 *
 * @param _name Symbolic name of the buffer pool
 * @param _buf_count Number of buffers in the pool
 * @param _buf_size Maximum size of each buffer in bytes
 */
#define TEST_BUF_POOL_DEFINE(_name, _buf_count, _buf_size)					\
	static uint8_t _name##_bufs[(_buf_count) * (_buf_size)];				\
	static uint16_t _name##_lengths[(_buf_count)];						\
	static struct test_buf_pool _name = {							\
		.bufs = _name##_bufs,								\
		.lengths = _name##_lengths,							\
		.buf_count = _buf_count,							\
		.buf_size = _buf_size,								\
	};											\
												\
	static void _name##_reset_rule_before(const struct ztest_unit_test *test, void *fixture)\
	{											\
		ARGS_UNUSED(test, fixture);							\
		test_buf_pool_reset(&_name);							\
	}											\
												\
	ZTEST_RULE(_name##_reset_rule, _name##_reset_rule_before, NULL)

#endif /* ZEPHYR_TESTS_DRIVERS_I2S_COMMON_TEST_BUF_H_ */
