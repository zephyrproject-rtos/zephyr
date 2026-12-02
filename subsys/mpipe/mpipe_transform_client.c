/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <zephyr/mpipe/mpipe_buffer.h>
#include <zephyr/mpipe/mpipe_dispatch.h>
#include <zephyr/mpipe/mpipe_transform_client.h>

/* Investigation aid, see mpipe_stage_stats.h */
#define MPIPE_STAGE_STATS IS_ENABLED(CONFIG_MPIPE_STAGE_STATS)
#if MPIPE_STAGE_STATS
#include "mpipe_stage_stats.h"
static struct mpipe_stage_stats client_stats;
#endif

LOG_MODULE_REGISTER(mpipe_transform_client, CONFIG_MPIPE_LOG_LEVEL);

static int mpipe_transform_client_process_fn(struct mpipe_pad *pad, struct net_buf *in_buf,
					     struct net_buf **out_buf)
{
	struct mpipe_transform *transform = (struct mpipe_transform *)pad->object.container;
	struct mpipe_transform_client *transform_client =
		(struct mpipe_transform_client *)transform;
	struct mpipe_buffer_meta *in_meta;
	struct mpipe_buffer_meta *out_meta;
	uint32_t in_used;
	uint32_t out_used;
	int ret;

	__ASSERT_NO_MSG(in_buf != NULL);
	__ASSERT_NO_MSG(out_buf != NULL);

	/* The processing function owns in_buf: every return path releases it */
	if (transform->out_pool == NULL || transform->out_pool->acquire_buffer == NULL) {
		net_buf_unref(in_buf);
		return -EINVAL;
	}

	*out_buf = NULL;

	/* The server reads the payload by address: it must be in the element's memory */
	if (transform->in_pool != NULL) {
		ret = mpipe_buffer_move_to_pool(transform->in_pool, in_buf, &in_buf);
		if (ret != 0) {
			LOG_ERR("Element %u: failed to copy the input into its pool (%d)",
				transform->element.object.id, ret);
			return ret;
		}
	}

	in_meta = mpipe_buffer_get_meta(in_buf);
	in_used = in_meta->bytes_used;

	ret = transform->out_pool->acquire_buffer(transform->out_pool, out_buf);
	if (ret != 0 || *out_buf == NULL) {
		LOG_ERR("Element %u: failed to acquire an output buffer (%d)",
			transform->element.object.id, ret);
		net_buf_unref(in_buf);
		return (ret != 0) ? ret : -ENOMEM;
	}

	out_meta = mpipe_buffer_get_meta(*out_buf);
	out_used = out_meta->bytes_used;

#if MPIPE_STAGE_STATS
	uint32_t t0 = k_cycle_get_32();
#endif

	ret = mpipe_rpc_channel_process(transform_client->channel, (uintptr_t)in_buf->data, in_used,
					(uintptr_t)(*out_buf)->data, (*out_buf)->size, &out_used);

#if MPIPE_STAGE_STATS
	if (mpipe_stage_stats_add(&client_stats, (out_used != 0U) ? 1U : 0U, in_used, in_used,
				  mpipe_stage_stats_elapsed_us(t0))) {
		LOG_INF("stats transform_client: %u out/s, in %u B/s, call %u/%u/%u us min/avg/max "
			"(%u ms)",
			mpipe_stage_stats_per_s(&client_stats, client_stats.count),
			mpipe_stage_stats_per_s(&client_stats, client_stats.bytes),
			client_stats.us_min, mpipe_stage_stats_us_avg(&client_stats),
			client_stats.us_max, client_stats.elapsed_ms);
		mpipe_stage_stats_reset(&client_stats);
	}
#endif
	if (ret != 0 || out_used > (*out_buf)->size) {
		LOG_ERR("Element %u: the server failed to process a buffer (%d, %u bytes out)",
			transform->element.object.id, ret, out_used);
		net_buf_unref(*out_buf);
		*out_buf = NULL;
		net_buf_unref(in_buf);

		return (ret != 0) ? ret : -EIO;
	}

	/* The server dropped this input: nothing goes on downstream */
	if (out_used == 0U) {
		net_buf_unref(*out_buf);
		*out_buf = NULL;
		net_buf_unref(in_buf);

		return 0;
	}

	out_meta->bytes_used = out_used;
	out_meta->pts = in_meta->pts;
	(*out_buf)->len = out_used;

	net_buf_unref(in_buf);

	return 0;
}

static int mpipe_transform_client_event_fn(struct mpipe_pad *pad, struct mpipe_dispatch *event)
{
	struct mpipe_transform_client *transform_client =
		(struct mpipe_transform_client *)pad->object.container;
	struct mpipe_buffer_pool *in_pool = transform_client->transform.in_pool;
	int ret;

	/* An element upstream that fills the pool has started it: this start then does nothing */
	if (event->type == MPIPE_DISPATCH_BUFFER_POOL && in_pool != NULL) {
		ret = mpipe_buffer_pool_start(in_pool);
		if (ret != 0) {
			LOG_ERR("Element %u: failed to start the input pool (%d)",
				transform_client->transform.element.object.id, ret);
			return ret;
		}
	}

	/* The server flushes first, so its last buffer precedes the event downstream */
	if (event->type == MPIPE_DISPATCH_EOS) {
		ret = mpipe_rpc_channel_eos(transform_client->channel);
		if (ret != 0) {
			LOG_ERR("Element %u: the server failed to end the stream (%d)",
				transform_client->transform.element.object.id, ret);
			return ret;
		}
	}

	return transform_client->base_event_fn(pad, event);
}

static int mpipe_transform_client_change_state(struct mpipe_element *self,
					       enum mpipe_state_change transition)
{
	struct mpipe_transform_client *transform_client = (struct mpipe_transform_client *)self;
	struct mpipe_transform *transform = &transform_client->transform;
	int ret;

	if (transition == MPIPE_STATE_CHANGE_READY_TO_PAUSED) {
		/*
		 * The server is first needed here, not when the element is initialized.
		 * The transition itself is the server's own business, see
		 * mpipe_transform_client_init().
		 */
		ret = mpipe_rpc_channel_open(transform_client->channel);
		if (ret != 0) {
			LOG_ERR("Element %u: failed to reach the remote transform (%d)",
				self->object.id, ret);
			return ret;
		}
	} else {
		ret = mpipe_rpc_channel_set_state(transform_client->channel, transition);
		if (ret != 0) {
			LOG_ERR("Element %u: the server refused the state change (%d)",
				self->object.id, ret);
			return ret;
		}
	}

	/* The pool is the element's to stop when nothing upstream adopted it */
	if (transition == MPIPE_STATE_CHANGE_PAUSED_TO_READY && transform->in_pool != NULL) {
		(void)mpipe_buffer_pool_stop(transform->in_pool);
	}

	return mpipe_transform_change_state(self, transition);
}

static int mpipe_transform_client_propose_buffer_pool(struct mpipe_transform *self,
						      struct mpipe_dispatch *query)
{
	if (self->in_pool != NULL) {
		mpipe_dispatch_propose_pool(query, self->in_pool);
	}

	return 0;
}

/* The element keeps its own pool: only the configuration is negotiated */
static int mpipe_transform_client_decide_buffer_pool(struct mpipe_transform *self,
						     struct mpipe_dispatch *query)
{
	const struct mpipe_buffer_pool_config *asked = &query->pool_cfg;
	struct mpipe_buffer_pool_config *config = &self->out_pool->config;

	/* What downstream holds comes on top of what the server needs */
	config->min_buffers = (uint8_t)MIN(
		(uint32_t)self->out_pool->req_config.min_buffers + asked->min_buffers, UINT8_MAX);

	config->align = MAX(config->align, asked->align);

	return 0;
}

int mpipe_transform_client_init(struct mpipe_transform_client *transform_client, uint8_t id)
{
	__ASSERT_NO_MSG(transform_client != NULL);

	struct mpipe_element *self = &transform_client->transform.element;
	struct mpipe_transform *transform = &transform_client->transform;
	int ret;

	__ASSERT_NO_MSG(transform_client->channel != NULL);

	ret = mpipe_transform_init(transform, id);
	if (ret != 0) {
		return ret;
	}

	mpipe_element_set_name(self, "transform_client");

	/* Only NORMAL mode is supported */
	transform->mode = MPIPE_TRANSFORM_MODE_NORMAL;

	self->change_state = mpipe_transform_client_change_state;

	transform_client->base_event_fn = transform->sink_pad.event_fn;
	transform->sink_pad.event_fn = mpipe_transform_client_event_fn;
	transform->sink_pad.process_fn = mpipe_transform_client_process_fn;
	transform->decide_buffer_pool = mpipe_transform_client_decide_buffer_pool;
	transform->propose_buffer_pool = mpipe_transform_client_propose_buffer_pool;

	return 0;
}
