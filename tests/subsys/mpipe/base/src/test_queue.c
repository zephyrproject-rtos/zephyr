/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/net_buf.h>
#include <zephyr/ztest.h>

#include <zephyr/mpipe/mpipe_buffer.h>
#include <zephyr/mpipe/mpipe_dispatch.h>
#include <zephyr/mpipe/mpipe_element.h>
#include <zephyr/mpipe/mpipe_pad.h>
#include <zephyr/mpipe/mpipe_object.h>
#include <zephyr/mpipe/mpipe_transform.h>
#include <zephyr/mpipe/base/mpipe_queue.h>

#define QUEUE_ID 1
#define BUFS_NUM 3
#define BUF_SIZE 16

NET_BUF_POOL_FIXED_DEFINE(test_pool, BUFS_NUM, BUF_SIZE, 0, NULL);

struct test_queue_fixture {
	struct mpipe_queue queue;
	struct net_buf *bufs[BUFS_NUM];
	bool paused;
};

static void *queue_suite_setup(void)
{
	static struct test_queue_fixture fixture;

	return &fixture;
}

static void queue_before(void *f)
{
	struct test_queue_fixture *fix = f;

	memset(fix, 0, sizeof(*fix));
	zassert_ok(mpipe_queue_init(&fix->queue, QUEUE_ID));

	for (uint8_t i = 0; i < BUFS_NUM; i++) {
		fix->bufs[i] = net_buf_alloc(&test_pool, K_NO_WAIT);
		zassert_not_null(fix->bufs[i], "buffer %u", i);
	}
}

static void queue_after(void *f)
{
	struct test_queue_fixture *fix = f;
	struct mpipe_element *element = &fix->queue.transform.element;

	/* A failed test leaves the queue PAUSED, with its thread and its buffers */
	if (fix->paused) {
		(void)element->change_state(element, MPIPE_STATE_CHANGE_PAUSED_TO_READY);
	}

	/* Whatever a failed test left in flight goes back to the pool */
	for (uint8_t i = 0; i < BUFS_NUM; i++) {
		if (fix->bufs[i] != NULL && fix->bufs[i]->ref > 0) {
			net_buf_unref(fix->bufs[i]);
		}
	}
}

ZTEST_SUITE(test_queue, NULL, queue_suite_setup, queue_before, queue_after, NULL);

static struct mpipe_element *queue_element(struct mpipe_queue *queue)
{
	return &queue->transform.element;
}

static struct mpipe_object *queue_object(struct mpipe_queue *queue)
{
	return &queue->transform.element.object;
}

/*
 * READY -> PAUSED creates the queue thread with an indefinite start delay,
 * so nothing consumes the msgq until PAUSED -> PLAYING: what the processing
 * function leaves in it can be inspected.
 */
static void queue_enter_paused(struct mpipe_queue *queue, uint8_t size, uint8_t leak)
{
	zassert_ok(mpipe_object_set_properties(queue_object(queue), MPIPE_PROP_BASE_QUEUE_SIZE,
					       MPIPE_PROP_INT(size), MPIPE_PROP_BASE_QUEUE_LEAK,
					       MPIPE_PROP_INT(leak), MPIPE_PROP_LIST_END));
	zassert_ok(queue_element(queue)->change_state(queue_element(queue),
						      MPIPE_STATE_CHANGE_READY_TO_PAUSED));
	CONTAINER_OF(queue, struct test_queue_fixture, queue)->paused = true;
}

static void queue_leave_paused(struct mpipe_queue *queue)
{
	zassert_ok(queue_element(queue)->change_state(queue_element(queue),
						      MPIPE_STATE_CHANGE_PAUSED_TO_READY));
	CONTAINER_OF(queue, struct test_queue_fixture, queue)->paused = false;
	zassert_equal(k_msgq_num_used_get(&queue->msgq), 0, "teardown left buffers queued");
}

static void queue_process(struct mpipe_queue *queue, struct net_buf *buf)
{
	struct net_buf *out = NULL;
	struct mpipe_pad *sink_pad = &queue->transform.sink_pad;

	zassert_ok(sink_pad->process_fn(sink_pad, buf, &out));
	zassert_is_null(out, "the queue hands nothing back synchronously");
}

static struct net_buf *queue_head(struct mpipe_queue *queue)
{
	struct net_buf *head = NULL;

	zassert_ok(k_msgq_peek(&queue->msgq, &head));

	return head;
}

ZTEST_F(test_queue, test_size_property_bounds_the_msgq)
{
	struct mpipe_queue *queue = &fixture->queue;
	uint8_t read_back = 0;

	zassert_ok(mpipe_object_set_properties(queue_object(queue), MPIPE_PROP_BASE_QUEUE_SIZE,
					       MPIPE_PROP_INT(1), MPIPE_PROP_LIST_END));

	zassert_equal(
		mpipe_object_set_properties(queue_object(queue), MPIPE_PROP_BASE_QUEUE_SIZE,
					    MPIPE_PROP_INT(CONFIG_MPIPE_BASE_QUEUE_MAX_SIZE + 1),
					    MPIPE_PROP_LIST_END),
		-EINVAL, "an out-of-range size is refused");
	zassert_equal(mpipe_object_set_properties(queue_object(queue), MPIPE_PROP_BASE_QUEUE_SIZE,
						  MPIPE_PROP_INT(UINT8_MAX + 2),
						  MPIPE_PROP_LIST_END),
		      -EINVAL, "a size that only fits once truncated is refused");
	zassert_ok(mpipe_object_get_properties(queue_object(queue), MPIPE_PROP_BASE_QUEUE_SIZE,
					       &read_back, MPIPE_PROP_LIST_END));
	zassert_equal(read_back, 1, "a refused size changed the queue");

	queue_enter_paused(queue, 2, MPIPE_BASE_QUEUE_LEAK_NONE);

	zassert_ok(mpipe_object_get_properties(queue_object(queue), MPIPE_PROP_BASE_QUEUE_SIZE,
					       &read_back, MPIPE_PROP_LIST_END));
	zassert_equal(read_back, 2);
	zassert_equal(queue->msgq.max_msgs, 2 + 2, "size plus the two sentinel slots");

	/* A queue that never drops takes its size and no more: the next buffer would wait */
	queue_process(queue, fixture->bufs[0]);
	queue_process(queue, fixture->bufs[1]);
	zassert_equal(k_msgq_num_used_get(&queue->msgq), 2);
	zassert_equal(k_sem_count_get(&queue->free_slots), 0, "a third buffer would not wait");

	queue_leave_paused(queue);
	zassert_equal(fixture->bufs[0]->ref, 0, "the stop did not release the queued buffers");
}

ZTEST_F(test_queue, test_leak_oldest_keeps_the_freshest)
{
	struct mpipe_queue *queue = &fixture->queue;

	queue_enter_paused(queue, 1, MPIPE_BASE_QUEUE_LEAK_OLDEST);

	for (uint8_t i = 0; i < BUFS_NUM; i++) {
		queue_process(queue, fixture->bufs[i]);
	}

	zassert_equal(k_msgq_num_used_get(&queue->msgq), 1);
	zassert_equal_ptr(queue_head(queue), fixture->bufs[2]);
	zassert_equal(fixture->bufs[0]->ref, 0, "the oldest was released");
	zassert_equal(fixture->bufs[1]->ref, 0, "the next oldest was released");

	queue_leave_paused(queue);
}

ZTEST_F(test_queue, test_leak_newest_keeps_the_order)
{
	struct mpipe_queue *queue = &fixture->queue;

	queue_enter_paused(queue, 1, MPIPE_BASE_QUEUE_LEAK_NEWEST);

	for (uint8_t i = 0; i < BUFS_NUM; i++) {
		queue_process(queue, fixture->bufs[i]);
	}

	zassert_equal(k_msgq_num_used_get(&queue->msgq), 1);
	zassert_equal_ptr(queue_head(queue), fixture->bufs[0]);
	zassert_equal(fixture->bufs[1]->ref, 0, "the arriving buffer was released");
	zassert_equal(fixture->bufs[2]->ref, 0, "the arriving buffer was released");

	queue_leave_paused(queue);
}

ZTEST_F(test_queue, test_leak_never_drops_eos)
{
	struct mpipe_queue *queue = &fixture->queue;
	struct mpipe_pad *sink_pad = &queue->transform.sink_pad;
	struct mpipe_dispatch eos = {.type = MPIPE_DISPATCH_EOS};

	queue_enter_paused(queue, 1, MPIPE_BASE_QUEUE_LEAK_OLDEST);

	queue_process(queue, fixture->bufs[0]);
	zassert_ok(sink_pad->event_fn(sink_pad, &eos));
	zassert_equal(k_msgq_num_used_get(&queue->msgq), 2, "EOS is queued behind the buffer");

	/* A full queue makes room from a buffer, never from the sentinel */
	queue_process(queue, fixture->bufs[1]);
	zassert_equal(fixture->bufs[0]->ref, 0, "the buffer ahead of EOS was released");
	zassert_equal(k_msgq_num_used_get(&queue->msgq), 2);

	queue_leave_paused(queue);
}

/* What the element downstream of the queue proposes */
static struct mpipe_buffer_pool_config peer_proposal;
static struct mpipe_buffer_pool *peer_pool;

static int fake_peer_pool_query(struct mpipe_pad *pad, struct mpipe_dispatch *query)
{
	ARG_UNUSED(pad);

	zassert_equal(query->type, MPIPE_DISPATCH_BUFFER_POOL, "unexpected query");
	if (peer_pool != NULL) {
		mpipe_dispatch_propose_pool(query, peer_pool);
	} else {
		query->pool_cfg = peer_proposal;
	}

	return 0;
}

/*
 * The buffers waiting in the queue are buffers the provider does not have,
 * so a proposal that passes through the queue grows by the queue's size.
 */
ZTEST_F(test_queue, test_a_proposal_grows_by_the_queue_size)
{
	struct mpipe_queue *queue = &fixture->queue;
	struct mpipe_pad peer;
	struct mpipe_structure caps;
	struct mpipe_dispatch query = {.type = MPIPE_DISPATCH_BUFFER_POOL, .caps = &caps};

	peer_proposal = (struct mpipe_buffer_pool_config){.size = 64, .min_buffers = 3};
	peer_pool = NULL;

	mpipe_pad_init(&peer, 0, MPIPE_PAD_SINK, MPIPE_PAD_ALWAYS);
	peer.query_fn = fake_peer_pool_query;
	mpipe_pad_link(&queue->transform.src_pad, &peer);

	queue_enter_paused(queue, 3, MPIPE_BASE_QUEUE_LEAK_NONE);
	zassert_ok(mpipe_pad_query(&queue->transform.sink_pad, &query), "pool query failed");

	zassert_is_null(query.pool, "the queue offers no pool of its own");
	zassert_equal(query.pool_cfg.min_buffers, 6, "3 proposed + 3 queued, got %u",
		      query.pool_cfg.min_buffers);
	zassert_equal(query.pool_cfg.size, 64, "the rest of the proposal must pass through");

	queue_leave_paused(queue);
}

/*
 * A pool offered downstream goes on upstream with the count grown by the size
 * of the queue. The queue takes no buffer from that pool, so it writes nothing
 * into it: whether its count applies depends on who adopts the pool upstream.
 */
ZTEST_F(test_queue, test_an_offered_pool_passes_through_untouched)
{
	struct mpipe_queue *queue = &fixture->queue;
	struct mpipe_buffer_pool pool = {0};
	struct mpipe_pad peer;
	struct mpipe_structure caps;
	struct mpipe_dispatch query = {.type = MPIPE_DISPATCH_BUFFER_POOL, .caps = &caps};
	const struct mpipe_buffer_pool_config req = {.size = 64, .min_buffers = 2};

	mpipe_buffer_pool_init(&pool);
	zassert_ok(mpipe_buffer_pool_set_req_config(&pool, &req));
	peer_pool = &pool;

	mpipe_pad_init(&peer, 0, MPIPE_PAD_SINK, MPIPE_PAD_ALWAYS);
	peer.query_fn = fake_peer_pool_query;
	mpipe_pad_link(&queue->transform.src_pad, &peer);

	queue_enter_paused(queue, 2, MPIPE_BASE_QUEUE_LEAK_NONE);
	zassert_ok(mpipe_pad_query(&queue->transform.sink_pad, &query), "pool query failed");

	zassert_equal_ptr(query.pool, &pool, "the downstream pool must reach upstream");
	zassert_equal(query.pool_cfg.min_buffers, 4, "2 required + 2 queued, got %u",
		      query.pool_cfg.min_buffers);
	zassert_equal(query.pool_cfg.size, 64, "the rest of the answer must pass through");
	zassert_equal(pool.config.min_buffers, 2, "the queue wrote %u into a pool it does not use",
		      pool.config.min_buffers);

	queue_leave_paused(queue);
	peer_pool = NULL;
}

/* An element that takes its buffers from the pool offered below the queue */
static int adopter_decide_buffer_pool(struct mpipe_transform *self, struct mpipe_dispatch *query)
{
	int ret = mpipe_buffer_pool_adopt(query->pool, &query->pool_cfg);

	if (ret == 0) {
		self->out_pool = query->pool;
	}

	return ret;
}

static uint8_t pool_starts;
static uint8_t pool_buffers_at_start;
static uint8_t peer_pool_events;

static int counting_pool_start(struct mpipe_buffer_pool *pool)
{
	pool_starts++;
	pool_buffers_at_start = pool->config.min_buffers;

	return 0;
}

static int fake_peer_pool_event(struct mpipe_pad *pad, struct mpipe_dispatch *event)
{
	ARG_UNUSED(pad);

	if (event->type == MPIPE_DISPATCH_BUFFER_POOL) {
		peer_pool_events++;
	}

	return 0;
}

/*
 * The element above the queue adopts the pool offered below it: its buffers
 * wait in the queue, so the pool gets what it requires plus the size of the
 * queue, from the adopter, when the answer reaches it. The query starts no
 * pool, and the buffer pool event starts this one once.
 */
ZTEST_F(test_queue, test_a_pool_adopted_above_the_queue_gets_its_size)
{
	static struct mpipe_transform adopter;
	struct mpipe_queue *queue = &fixture->queue;
	struct mpipe_buffer_pool pool = {0};
	struct mpipe_pad peer;
	struct mpipe_structure caps;
	struct mpipe_dispatch query = {.type = MPIPE_DISPATCH_BUFFER_POOL, .caps = &caps};
	struct mpipe_dispatch event = {.type = MPIPE_DISPATCH_BUFFER_POOL};
	const struct mpipe_buffer_pool_config req = {.size = 64, .min_buffers = 2};

	mpipe_buffer_pool_init(&pool);
	zassert_ok(mpipe_buffer_pool_set_req_config(&pool, &req));
	pool.start = counting_pool_start;
	peer_pool = &pool;
	pool_starts = 0;
	pool_buffers_at_start = 0;
	peer_pool_events = 0;

	zassert_ok(mpipe_transform_init(&adopter, QUEUE_ID + 1));
	adopter.mode = MPIPE_TRANSFORM_MODE_NORMAL;
	adopter.decide_buffer_pool = adopter_decide_buffer_pool;

	mpipe_pad_init(&peer, 0, MPIPE_PAD_SINK, MPIPE_PAD_ALWAYS);
	peer.query_fn = fake_peer_pool_query;
	peer.event_fn = fake_peer_pool_event;
	mpipe_pad_link(&adopter.src_pad, &queue->transform.sink_pad);
	mpipe_pad_link(&queue->transform.src_pad, &peer);

	queue_enter_paused(queue, 2, MPIPE_BASE_QUEUE_LEAK_NONE);
	zassert_ok(mpipe_pad_query(&adopter.sink_pad, &query), "pool query failed");

	zassert_equal_ptr(adopter.out_pool, &pool, "the pool was not adopted");
	zassert_false(pool.started, "the query started the pool");
	zassert_equal(pool.config.min_buffers, 4, "2 required + 2 queued, got %u",
		      pool.config.min_buffers);

	zassert_ok(mpipe_pad_send_event(&adopter.sink_pad, &event), "pool event failed");

	zassert_true(pool.started, "the event did not start the pool");
	zassert_equal(pool_starts, 1, "the pool was started %u times", pool_starts);
	zassert_equal(pool_buffers_at_start, 4, "the pool started with %u buffers",
		      pool_buffers_at_start);
	zassert_equal(peer_pool_events, 1, "the event did not go on downstream");

	queue_leave_paused(queue);
	zassert_ok(mpipe_buffer_pool_stop(&pool));
	peer_pool = NULL;
}
