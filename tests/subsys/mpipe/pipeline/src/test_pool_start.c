/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>

#include <zephyr/mpipe/mpipe.h>
#include <zephyr/mpipe/mpipe_fake_src.h>
#include <zephyr/mpipe/mpipe_sink.h>
#include <zephyr/mpipe/mpipe_transform.h>

/*
 * The pools of a pipeline are settled by the buffer pool query and started by
 * the buffer pool event the source sends afterwards, both on READY -> PAUSED.
 * Each of the two transforms below has an output pool of its own that counts
 * its starts and can be told to fail.
 */

enum {
	PIPE_ID,
	SRC_ID,
	FIRST_ID,
	SECOND_ID,
	SINK_ID,
};

struct pool_transform {
	struct mpipe_transform transform;
	struct mpipe_buffer_pool pool;
	uint8_t starts;
	uint8_t stops;
	/* Was the pool of the source started when this one was asked to start? */
	bool src_pool_was_started;
	/* Refuse the next start, once */
	bool fail_next_start;
};

struct test_pool_start_fixture {
	struct mpipe pipeline;
	struct mpipe_fake_src fake_src;
	struct pool_transform first;
	struct pool_transform second;
	struct mpipe_sink sink;
};

static struct test_pool_start_fixture test_state;

static int pool_transform_start(struct mpipe_buffer_pool *pool)
{
	struct pool_transform *self = CONTAINER_OF(pool, struct pool_transform, pool);

	self->src_pool_was_started = test_state.fake_src.pool.started;

	if (self->fail_next_start) {
		self->fail_next_start = false;
		return -ENOMEM;
	}

	self->starts++;

	return 0;
}

static int pool_transform_stop(struct mpipe_buffer_pool *pool)
{
	struct pool_transform *self = CONTAINER_OF(pool, struct pool_transform, pool);

	self->stops++;

	return 0;
}

static void pool_transform_init(struct pool_transform *self, uint8_t id)
{
	const struct mpipe_buffer_pool_config req = {.size = 16, .min_buffers = 1};

	zassert_ok(mpipe_transform_init(&self->transform, id));
	mpipe_buffer_pool_init(&self->pool);
	zassert_ok(mpipe_buffer_pool_set_req_config(&self->pool, &req));
	self->pool.start = pool_transform_start;
	self->pool.stop = pool_transform_stop;

	self->transform.mode = MPIPE_TRANSFORM_MODE_NORMAL;
	self->transform.out_pool = &self->pool;
}

static void *pool_start_suite_setup(void)
{
	return &test_state;
}

static void pool_start_before(void *f)
{
	struct test_pool_start_fixture *fix = f;

	memset(fix, 0, sizeof(*fix));

	zassert_ok(mpipe_pipeline_init(&fix->pipeline, PIPE_ID));
	zassert_ok(mpipe_fake_src_init(&fix->fake_src, SRC_ID));
	pool_transform_init(&fix->first, FIRST_ID);
	pool_transform_init(&fix->second, SECOND_ID);
	zassert_ok(mpipe_sink_init(&fix->sink, SINK_ID));

	zassert_ok(mpipe_bin_add(
		(struct mpipe_bin *)&fix->pipeline, (struct mpipe_element *)&fix->fake_src,
		(struct mpipe_element *)&fix->first, (struct mpipe_element *)&fix->second,
		(struct mpipe_element *)&fix->sink, NULL));
	zassert_ok(mpipe_element_link(
		(struct mpipe_element *)&fix->fake_src, (struct mpipe_element *)&fix->first,
		(struct mpipe_element *)&fix->second, (struct mpipe_element *)&fix->sink, NULL));
}

static void pool_start_after(void *f)
{
	struct test_pool_start_fixture *fix = f;

	(void)mpipe_element_set_state((struct mpipe_element *)&fix->pipeline, MPIPE_STATE_READY);
}

ZTEST_SUITE(test_pool_start, NULL, pool_start_suite_setup, pool_start_before, pool_start_after,
	    NULL);

/*
 * Every pool is started when the pipeline is PAUSED, once, and the source
 * starts its own before it sends the event that starts the others: an element
 * that offered a pool can then tell whether the source adopted it.
 */
ZTEST_F(test_pool_start, test_the_pools_start_when_the_pipeline_pauses)
{
	struct mpipe_element *pipeline = (struct mpipe_element *)&fixture->pipeline;

	zassert_ok(mpipe_element_set_state(pipeline, MPIPE_STATE_PAUSED));

	zassert_true(fixture->fake_src.pool.started, "the pool of the source is not started");
	zassert_equal(fixture->first.starts, 1, "started %u times", fixture->first.starts);
	zassert_equal(fixture->second.starts, 1, "started %u times", fixture->second.starts);
	zassert_true(fixture->first.src_pool_was_started, "the source started its pool last");

	zassert_ok(mpipe_element_set_state(pipeline, MPIPE_STATE_READY));

	zassert_false(fixture->fake_src.pool.started, "the pool of the source is still started");
	zassert_false(fixture->first.pool.started);
	zassert_false(fixture->second.pool.started);
}

/*
 * A pool that cannot be started fails READY -> PAUSED with its error. The
 * pools started before it are stopped, the one of the source included, so the
 * next attempt starts from the same state.
 */
ZTEST_F(test_pool_start, test_a_pool_that_fails_to_start_fails_the_pause)
{
	struct mpipe_element *pipeline = (struct mpipe_element *)&fixture->pipeline;

	fixture->second.fail_next_start = true;
	zassert_equal(mpipe_element_set_state(pipeline, MPIPE_STATE_PAUSED), -ENOMEM);

	zassert_equal(pipeline->current_state, MPIPE_STATE_READY);
	zassert_equal(fixture->first.starts, 1, "the pool before the failing one did not start");
	zassert_equal(fixture->first.stops, 1, "the pool before the failing one was not stopped");
	zassert_false(fixture->first.pool.started);
	zassert_false(fixture->second.pool.started);
	zassert_false(fixture->fake_src.pool.started, "the pool of the source is still started");

	zassert_ok(mpipe_element_set_state(pipeline, MPIPE_STATE_PAUSED),
		   "the second attempt failed");
	zassert_equal(fixture->second.starts, 1);
	zassert_true(fixture->fake_src.pool.started);
}
