/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>

#include <zephyr/mpipe/mpipe.h>
#include <zephyr/mpipe/mpipe_sink.h>
#include <zephyr/mpipe/mpipe_src.h>

/*
 * A source whose pool gives free buffers puts its data in them with the fill
 * hook of the base source. The pool is then only a place to take buffers from,
 * so the source below can also take them from the pool its sink offers.
 */

enum {
	PIPE_ID,
	SRC_ID,
	SINK_ID,
};

#define FILL_BUF_SIZE 16U
#define FILL_BUF_NUM  2U

NET_BUF_POOL_FIXED_DEFINE(fill_src_nb_pool, FILL_BUF_NUM, FILL_BUF_SIZE,
			  sizeof(struct mpipe_buffer_meta), mpipe_buffer_destroy);
NET_BUF_POOL_FIXED_DEFINE(fill_sink_nb_pool, FILL_BUF_NUM, FILL_BUF_SIZE,
			  sizeof(struct mpipe_buffer_meta), mpipe_buffer_destroy);

/* A pool of free buffers that counts what is asked of it */
struct counting_pool {
	struct mpipe_buffer_pool pool;
	uint8_t starts;
	uint8_t stops;
	uint8_t acquired;
};

struct test_src_fill_fixture {
	struct mpipe pipeline;
	struct mpipe_src src;
	struct mpipe_sink sink;
	struct counting_pool src_pool;
	struct counting_pool sink_pool;
	/* Take the buffers from the pool the sink offers */
	bool adopt;
	/* The buffers the fill hook still fills before it returns fill_end */
	uint8_t to_fill;
	int fill_end;
	uint8_t filled;
	/* What reached the sink */
	uint8_t received;
	uint8_t last_byte;
	const struct mpipe_buffer_pool *last_pool;
	/* The hook has returned fill_end */
	bool ended;
};

static struct test_src_fill_fixture test_state;

static int counting_pool_start(struct mpipe_buffer_pool *pool)
{
	CONTAINER_OF(pool, struct counting_pool, pool)->starts++;

	return 0;
}

static int counting_pool_stop(struct mpipe_buffer_pool *pool)
{
	CONTAINER_OF(pool, struct counting_pool, pool)->stops++;

	return 0;
}

static int counting_pool_acquire(struct mpipe_buffer_pool *pool, struct net_buf **buf)
{
	struct mpipe_buffer_meta *meta;

	*buf = net_buf_alloc_len(pool->nb_pool, FILL_BUF_SIZE, K_NO_WAIT);
	if (*buf == NULL) {
		return -ENOBUFS;
	}

	meta = mpipe_buffer_get_meta(*buf);
	meta->pool = pool;
	meta->bytes_used = 0;
	meta->pts = 0;
	(*buf)->len = 0;

	CONTAINER_OF(pool, struct counting_pool, pool)->acquired++;

	return 0;
}

static void counting_pool_init(struct counting_pool *self, struct net_buf_pool *nb_pool)
{
	const struct mpipe_buffer_pool_config req = {.size = FILL_BUF_SIZE, .min_buffers = 1};

	mpipe_buffer_pool_init(&self->pool);
	self->pool.nb_pool = nb_pool;
	zassert_ok(mpipe_buffer_pool_set_req_config(&self->pool, &req));
	self->pool.start = counting_pool_start;
	self->pool.stop = counting_pool_stop;
	self->pool.acquire_buffer = counting_pool_acquire;
}

static int fill_src_fill(struct mpipe_src *src, struct net_buf *buf)
{
	ARG_UNUSED(src);

	if (test_state.to_fill == 0U) {
		test_state.ended = true;
		return test_state.fill_end;
	}

	test_state.to_fill--;
	test_state.filled++;

	buf->data[0] = test_state.filled;
	buf->len = 1;
	mpipe_buffer_get_meta(buf)->bytes_used = 1;

	return 0;
}

static int fill_src_decide_buffer_pool(struct mpipe_src *src, struct mpipe_dispatch *query)
{
	src->pool =
		(test_state.adopt && query->pool != NULL) ? query->pool : &test_state.src_pool.pool;

	return 0;
}

static int fill_sink_propose_buffer_pool(struct mpipe_sink *sink, struct mpipe_dispatch *query)
{
	ARG_UNUSED(sink);

	query->pool = &test_state.sink_pool.pool;

	return 0;
}

static int fill_sink_process_fn(struct mpipe_pad *pad, struct net_buf *in_buf,
				struct net_buf **out_buf)
{
	ARG_UNUSED(pad);

	test_state.received++;
	test_state.last_byte = in_buf->data[0];
	test_state.last_pool = mpipe_buffer_get_meta(in_buf)->pool;

	net_buf_unref(in_buf);
	*out_buf = NULL;

	return 0;
}

static void *src_fill_suite_setup(void)
{
	return &test_state;
}

static void src_fill_before(void *f)
{
	struct test_src_fill_fixture *fix = f;

	memset(fix, 0, sizeof(*fix));
	fix->fill_end = -ENODATA;

	zassert_ok(mpipe_pipeline_init(&fix->pipeline, PIPE_ID));
	zassert_ok(mpipe_src_init(&fix->src, SRC_ID));
	zassert_ok(mpipe_sink_init(&fix->sink, SINK_ID));

	counting_pool_init(&fix->src_pool, &fill_src_nb_pool);
	counting_pool_init(&fix->sink_pool, &fill_sink_nb_pool);

	fix->src.pool = &fix->src_pool.pool;
	fix->src.fill = fill_src_fill;
	fix->src.decide_buffer_pool = fill_src_decide_buffer_pool;
	fix->sink.propose_buffer_pool = fill_sink_propose_buffer_pool;
	fix->sink.sink_pad.process_fn = fill_sink_process_fn;

	zassert_ok(mpipe_bin_add((struct mpipe_bin *)&fix->pipeline,
				 (struct mpipe_element *)&fix->src,
				 (struct mpipe_element *)&fix->sink, NULL));
	zassert_ok(mpipe_element_link((struct mpipe_element *)&fix->src,
				      (struct mpipe_element *)&fix->sink, NULL));
}

static void src_fill_after(void *f)
{
	struct test_src_fill_fixture *fix = f;

	(void)mpipe_element_set_state((struct mpipe_element *)&fix->pipeline, MPIPE_STATE_READY);
}

ZTEST_SUITE(test_src_fill, NULL, src_fill_suite_setup, src_fill_before, src_fill_after, NULL);

/* Play until the hook has ended the stream, and let the thread pause itself */
static void play_to_the_end(struct test_src_fill_fixture *fix)
{
	struct mpipe_element *pipeline = (struct mpipe_element *)&fix->pipeline;

	zassert_ok(mpipe_element_set_state(pipeline, MPIPE_STATE_PLAYING));

	for (uint8_t i = 0; i < 100U && !fix->ended; i++) {
		k_msleep(10);
	}

	zassert_true(fix->ended, "the hook was never asked for the buffer that ends the stream");
	k_msleep(20);
}

/* Each buffer of the pool goes through the hook and reaches the sink with its data */
ZTEST_F(test_src_fill, test_the_hook_fills_the_buffers_of_the_pool)
{
	fixture->to_fill = 3;

	play_to_the_end(fixture);

	zassert_equal(fixture->filled, 3);
	zassert_equal(fixture->received, 3, "%u buffers reached the sink", fixture->received);
	zassert_equal(fixture->last_byte, 3, "the last buffer does not hold the data of the hook");
	zassert_equal_ptr(fixture->last_pool, &fixture->src_pool.pool);
}

/* The buffer the hook refuses goes back to its pool: the pool is not left short */
ZTEST_F(test_src_fill, test_a_refused_buffer_is_released)
{
	struct net_buf *first;
	struct net_buf *second;

	fixture->to_fill = 1;
	fixture->fill_end = -EIO;

	play_to_the_end(fixture);

	zassert_equal(fixture->received, 1);
	zassert_equal(fixture->src_pool.acquired, 2, "the hook was not asked for a second buffer");

	first = net_buf_alloc_len(&fill_src_nb_pool, FILL_BUF_SIZE, K_NO_WAIT);
	second = net_buf_alloc_len(&fill_src_nb_pool, FILL_BUF_SIZE, K_NO_WAIT);
	zassert_not_null(first);
	zassert_not_null(second, "the refused buffer was not released");

	mpipe_buffer_get_meta(first)->pool = NULL;
	mpipe_buffer_get_meta(second)->pool = NULL;
	net_buf_unref(first);
	net_buf_unref(second);
}

/*
 * A source that takes the pool its sink offers: the base source starts and
 * stops that pool, and the buffers that reach the sink are from it.
 */
ZTEST_F(test_src_fill, test_a_source_fills_the_pool_it_adopted)
{
	struct mpipe_element *pipeline = (struct mpipe_element *)&fixture->pipeline;

	fixture->adopt = true;
	fixture->to_fill = 2;

	zassert_ok(mpipe_element_set_state(pipeline, MPIPE_STATE_PAUSED));
	zassert_equal(fixture->sink_pool.starts, 1, "the adopted pool was not started");
	zassert_equal(fixture->src_pool.starts, 0, "the pool the source left was started");

	play_to_the_end(fixture);

	zassert_equal(fixture->received, 2);
	zassert_equal_ptr(fixture->last_pool, &fixture->sink_pool.pool);
	zassert_equal(fixture->src_pool.acquired, 0);

	zassert_ok(mpipe_element_set_state(pipeline, MPIPE_STATE_READY));
	zassert_false(fixture->sink_pool.pool.started, "the adopted pool is still started");
	zassert_true(fixture->sink_pool.stops >= 1);
}
