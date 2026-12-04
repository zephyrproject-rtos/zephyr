/*
 * SPDX-FileCopyrightText: Copyright 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "test_buf.h"

#include <string.h>
#include <zephyr/ztest.h>

#define TEST_BUF_DATA_PRNG_SEED 1234
#define TEST_BUF_UNUSED_PRNG_SEED 5678

static uint8_t prng_random(uint32_t *prng_state)
{
	*prng_state = ((1103515245 * (*prng_state)) + 12345) % (1U << 31);
	return (uint8_t)(*prng_state & 0xFF);
}

static uint8_t *get_buf(struct test_buf_pool *buf_pool, uint16_t it)
{
	uint16_t idx;

	idx = it % buf_pool->buf_count;

	return &buf_pool->bufs[idx * buf_pool->buf_size];
}

static void set_buf_len(struct test_buf_pool *buf_pool, uint16_t it, uint16_t len)
{
	uint16_t idx;

	idx = it % buf_pool->buf_count;
	buf_pool->lengths[idx] = len;
}

static uint16_t get_buf_len(struct test_buf_pool *buf_pool, uint16_t it)
{
	uint16_t idx;

	idx = it % buf_pool->buf_count;

	return buf_pool->lengths[idx];
}

static void fill_unused_buf(struct test_buf_pool *buf_pool, uint16_t it)
{
	uint32_t prng_state;
	uint8_t *buf;

	prng_state = TEST_BUF_UNUSED_PRNG_SEED;
	buf = get_buf(buf_pool, it);

	for (uint16_t i = 0; i < buf_pool->buf_size; i++) {
		buf[i] = prng_random(&prng_state);
	}
}

static void validate_unused_buf(struct test_buf_pool *buf_pool, uint16_t it)
{
	uint32_t prng_state;
	const uint8_t *buf;

	prng_state = TEST_BUF_UNUSED_PRNG_SEED;
	buf = get_buf(buf_pool, it);

	for (uint16_t i = 0; i < buf_pool->buf_size; i++) {
		zassert_equal(buf[i], prng_random(&prng_state),
			      "The unused buffer %u was modified at pos %u",
			      it % buf_pool->buf_count, i);
	}
}

static void validate_active_buf_tail(struct test_buf_pool *buf_pool, uint16_t it)
{
	uint32_t prng_state;
	const uint8_t *buf;
	uint16_t buf_len;

	prng_state = TEST_BUF_UNUSED_PRNG_SEED;
	buf = get_buf(buf_pool, it);
	buf_len = get_buf_len(buf_pool, it);

	for (uint16_t i = 0; i < buf_len; i++) {
		(void)prng_random(&prng_state);
	}

	for (uint16_t i = buf_len; i < buf_pool->buf_size; i++) {
		zassert_equal(buf[i], prng_random(&prng_state),
			      "The active buffer %u tail was modified at pos %u",
			      it % buf_pool->buf_count, i);
	}
}

static void validate_buf_pool(struct test_buf_pool *buf_pool)
{
	uint16_t unused_end_it;

	for (uint16_t it = buf_pool->tail_it; it < buf_pool->head_it; it++) {
		validate_active_buf_tail(buf_pool, it);
	}

	unused_end_it = buf_pool->tail_it + buf_pool->buf_count;

	for (uint16_t it = buf_pool->head_it; it < unused_end_it; it++) {
		validate_unused_buf(buf_pool, it);
	}
}

void test_buf_pool_reset(struct test_buf_pool *buf_pool)
{
	for (uint16_t it = 0; it < buf_pool->buf_count; it++) {
		fill_unused_buf(buf_pool, it);
	}

	memset(buf_pool->lengths, 0, buf_pool->buf_count * sizeof(uint16_t));
	buf_pool->head_it = 0;
	buf_pool->head_prng_state = TEST_BUF_DATA_PRNG_SEED;
	buf_pool->tail_it = 0;
	buf_pool->tail_prng_state = TEST_BUF_DATA_PRNG_SEED;
}

void test_buf_pool_push_tx(struct test_buf_pool *buf_pool,
			   uint8_t **buf,
			   size_t buf_len)
{
	validate_buf_pool(buf_pool);

	zassert_true((buf_pool->head_it - buf_pool->tail_it) < buf_pool->buf_count);
	zassert_true(buf_len <= buf_pool->buf_size);

	*buf = get_buf(buf_pool, buf_pool->head_it);
	set_buf_len(buf_pool, buf_pool->head_it, buf_len);

	for (size_t i = 0; i < buf_len; i++) {
		(*buf)[i] = prng_random(&buf_pool->head_prng_state);
	}

	buf_pool->head_it++;
}

void test_buf_pool_pop_tx(struct test_buf_pool *buf_pool,
			  const uint8_t *buf,
			  size_t buf_len)
{
	const uint8_t *tx_buf;
	uint8_t val;

	validate_buf_pool(buf_pool);

	zassert_not_null(buf);
	zassert_true(buf_pool->head_it > buf_pool->tail_it);
	zassert_equal(buf_len, get_buf_len(buf_pool, buf_pool->tail_it));

	tx_buf = get_buf(buf_pool, buf_pool->tail_it);

	for (size_t i = 0; i < buf_len; i++) {
		val = prng_random(&buf_pool->tail_prng_state);
		zassert_equal(buf[i], val, "The tx data is invalid at pos %zu", i);

		if (tx_buf != buf) {
			zassert_equal(tx_buf[i], val, "The tx buffer was modified at pos %zu", i);
		}
	}

	fill_unused_buf(buf_pool, buf_pool->tail_it);
	buf_pool->tail_it++;
}

void test_buf_pool_drop_tx(struct test_buf_pool *buf_pool)
{
	uint16_t buf_len;

	validate_buf_pool(buf_pool);

	zassert_true(buf_pool->head_it > buf_pool->tail_it);

	buf_len = get_buf_len(buf_pool, buf_pool->tail_it);

	for (size_t i = 0; i < buf_len; i++) {
		(void)prng_random(&buf_pool->tail_prng_state);
	}

	fill_unused_buf(buf_pool, buf_pool->tail_it);
	buf_pool->tail_it++;
}

void test_buf_pool_push_rx(struct test_buf_pool *buf_pool,
			   uint8_t **buf,
			   size_t buf_len)
{
	validate_buf_pool(buf_pool);

	zassert_true((buf_pool->head_it - buf_pool->tail_it) < buf_pool->buf_count);
	zassert_true(buf_len <= buf_pool->buf_size);

	*buf = get_buf(buf_pool, buf_pool->head_it);
	set_buf_len(buf_pool, buf_pool->head_it, buf_len);
	buf_pool->head_it++;
}

void test_buf_pool_fill_rx(struct test_buf_pool *buf_pool,
			   uint8_t *buf,
			   size_t buf_len)
{
	uint32_t prng_state;

	zassert_true(buf_pool->head_it > buf_pool->tail_it);
	zassert_equal(buf_len, get_buf_len(buf_pool, buf_pool->tail_it));

	prng_state = buf_pool->tail_prng_state;

	for (size_t i = 0; i < buf_len; i++) {
		buf[i] = prng_random(&prng_state);
	}
}

void test_buf_pool_pop_rx(struct test_buf_pool *buf_pool)
{
	const uint8_t *buf;
	uint16_t buf_len;

	validate_buf_pool(buf_pool);

	zassert_true(buf_pool->head_it > buf_pool->tail_it);

	buf = get_buf(buf_pool, buf_pool->tail_it);
	buf_len = get_buf_len(buf_pool, buf_pool->tail_it);

	for (size_t i = 0; i < buf_len; i++) {
		zassert_equal(buf[i], prng_random(&buf_pool->tail_prng_state),
			      "The rx data is invalid at pos %zu", i);
	}

	fill_unused_buf(buf_pool, buf_pool->tail_it);
	buf_pool->tail_it++;
}

void test_buf_pool_drop_rx(struct test_buf_pool *buf_pool)
{
	validate_buf_pool(buf_pool);

	zassert_true(buf_pool->head_it > buf_pool->tail_it);

	fill_unused_buf(buf_pool, buf_pool->tail_it);
	buf_pool->tail_it++;
}
