/*
 * Copyright 2025-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>

#include <zephyr/mpipe/mpipe_buffer.h>
#include <zephyr/mpipe/mpipe_dispatch.h>
#include <zephyr/mpipe/mpipe_element.h>
#include <zephyr/mpipe/mpipe_message.h>
#include <zephyr/mpipe/mpipe_object.h>
#include <zephyr/mpipe/mpipe_pad.h>
#include <zephyr/mpipe/mpipe_src.h>
#include <zephyr/mpipe/mpipe_structure.h>

LOG_MODULE_REGISTER(mpipe_src, CONFIG_MPIPE_LOG_LEVEL);

#define SRC_PAD_ID 0

int mpipe_src_set_property(struct mpipe_object *obj, uint32_t key, const void *val)
{
	struct mpipe_src *src = (struct mpipe_src *)obj;

	switch (key) {
	case MPIPE_PROP_SRC_NUM_BUFS:
		src->num_buffers = (uint32_t)POINTER_TO_UINT(val);
		return 0;
	default:
		LOG_ERR("Element %u: unknown property %u", obj->id, key);
		return -ENOTSUP;
	}
}

int mpipe_src_get_property(struct mpipe_object *obj, uint32_t key, void *val)
{
	struct mpipe_src *src = (struct mpipe_src *)obj;

	switch (key) {
	case MPIPE_PROP_SRC_NUM_BUFS:
		*(uint32_t *)val = src->num_buffers;
		break;
	default:
		LOG_ERR("Element %u: unknown property %u", obj->id, key);
		return -ENOTSUP;
	}

	return 0;
}

static int mpipe_src_set_caps(struct mpipe_src *src, const struct mpipe_structure *caps)
{
	__ASSERT_NO_MSG(src != NULL);

	return mpipe_pad_set_caps(&src->src_pad, caps);
}

static int mpipe_src_query(struct mpipe_pad *pad, struct mpipe_dispatch *query)
{
	switch (query->type) {
	case MPIPE_DISPATCH_CAPS:
		return mpipe_pad_answer_caps_query(pad, query);
	default:
		return -ENOTSUP;
	}
}

/* Offer one candidate downstream; -ENODATA says the peer refuses it, the rest is an error */
static int mpipe_src_offer_candidate(struct mpipe_src *src, const struct mpipe_structure *candidate)
{
	/* The peer answers into the query's storage, so offer a copy of the candidate */
	struct mpipe_structure caps_storage = *candidate;
	struct mpipe_dispatch caps_query = {
		.type = MPIPE_DISPATCH_CAPS,
		.caps = &caps_storage,
	};
	int ret;

	ret = mpipe_pad_query(src->src_pad.peer, &caps_query);
	if (ret != 0) {
		return ret;
	}

	/* Store negotiated (possibly unfixed) caps on the src pad */
	return mpipe_pad_set_caps(&src->src_pad, &caps_storage);
}

static int mpipe_src_negotiate(struct mpipe_src *src)
{
	struct mpipe_structure candidate;
	struct mpipe_structure fixated;
	struct mpipe_structure event_caps;
	uint32_t index;
	bool is_fixated;
	int ret;

	if (src->src_pad.peer == NULL) {
		return -ENOTCONN;
	}

	/* Offer the capabilities one at a time and keep the first the peer accepts */
	for (index = 0;; index++) {
		ret = mpipe_pad_enum_caps(&src->src_pad, index, NULL, &candidate);
		if (ret == -EAGAIN) {
			continue;
		}

		if (ret == -ENOENT) {
			/* No capability at all is a caller error, not a failed negotiation */
			return (index == 0) ? -EINVAL : -ENODATA;
		}

		if (ret != 0) {
			return ret;
		}

		ret = mpipe_src_offer_candidate(src, &candidate);
		if (ret == 0) {
			break;
		}

		if (ret != -ENODATA) {
			return ret;
		}
	}

	is_fixated = (mpipe_structure_fixate(&src->src_pad.caps, &fixated) == 0);

	/* The event carries a copy: elements replace it with what crosses them */
	if (is_fixated) {
		event_caps = fixated;
	}

	struct mpipe_dispatch caps_event = {
		.type = MPIPE_DISPATCH_CAPS,
		.caps = is_fixated ? &event_caps : NULL,
	};

	ret = mpipe_pad_send_event(src->src_pad.peer, &caps_event);

	/* Apply the fixated capability to the element itself */
	if (is_fixated) {
		if (ret == 0) {
			ret = src->set_caps(src, &fixated);
		}

		if (ret != 0) {
			return ret;
		}
	}

	/* Query the peer's buffer pool proposal */
	struct mpipe_dispatch pool_query = {
		.type = MPIPE_DISPATCH_BUFFER_POOL,
		.caps = &src->src_pad.caps,
	};

	ret = mpipe_pad_query(src->src_pad.peer, &pool_query);
	if (ret != 0) {
		return ret;
	}

	/* Decide the buffer pool */
	if (src->decide_buffer_pool != NULL) {
		return src->decide_buffer_pool(src, &pool_query);
	}

	return 0;
}

/* Start the pool of the source, then let the elements downstream start theirs */
static int mpipe_src_start_pools(struct mpipe_src *src)
{
	struct mpipe_dispatch pool_event = {.type = MPIPE_DISPATCH_BUFFER_POOL};
	uint8_t id = src->element.object.id;
	int ret;

	/* A source cannot stream without a pool to take its buffers from */
	ret = (src->pool != NULL) ? mpipe_buffer_pool_configure(src->pool, &src->src_pad.caps)
				  : -EINVAL;
	if (ret != 0) {
		LOG_ERR("Element %u: failed to configure the buffer pool (%d)", id, ret);
		return ret;
	}

	ret = mpipe_buffer_pool_start(src->pool);
	if (ret != 0) {
		LOG_ERR("Element %u: failed to start the buffer pool (%d)", id, ret);
		return ret;
	}

	/* The source starts first: a pool it adopted is started when its owner gets the event */
	ret = mpipe_pad_send_event(src->src_pad.peer, &pool_event);
	if (ret != 0) {
		LOG_ERR("Element %u: a buffer pool downstream failed to start (%d)", id, ret);
		(void)mpipe_buffer_pool_stop(src->pool);
	}

	return ret;
}

int mpipe_src_change_state(struct mpipe_element *self, enum mpipe_state_change transition)
{
	struct mpipe_src *src = (struct mpipe_src *)self;
	int neg_ret;
	int pool_ret;

	switch (transition) {
	case MPIPE_STATE_CHANGE_READY_TO_PAUSED:
		/* Perform negotiation */
		neg_ret = mpipe_src_negotiate(src);
		if (neg_ret < 0) {
			struct mpipe_message msg = {
				.origin = self,
				.type = MPIPE_MESSAGE_ERROR,
				.domain = MPIPE_ERROR_CAPS,
				.code = neg_ret,
			};

			LOG_ERR("Element %u: negotiation failed (%d)", self->object.id, neg_ret);
			(void)mpipe_message_post(&msg);
			return neg_ret;
		}

		/* The pool query settled every pool: start them */
		pool_ret = mpipe_src_start_pools(src);
		if (pool_ret != 0) {
			struct mpipe_message msg = {
				.origin = self,
				.type = MPIPE_MESSAGE_ERROR,
				.domain = MPIPE_ERROR_BUFFER_POOL,
				.code = pool_ret,
			};

			(void)mpipe_message_post(&msg);
			return pool_ret;
		}

		break;
	case MPIPE_STATE_CHANGE_PAUSED_TO_READY:
		/* The pads are reset whether or not the pool stops */
		mpipe_element_reset_pad_caps(self);

		/* Stop the pool started on READY -> PAUSED */
		if (src->pool != NULL) {
			pool_ret = mpipe_buffer_pool_stop(src->pool);
			if (pool_ret != 0) {
				LOG_ERR("Element %u: failed to stop the buffer pool (%d)",
					self->object.id, pool_ret);
				return pool_ret;
			}
		}

		break;
	default:
		break;
	}

	return 0;
}

int mpipe_src_init(struct mpipe_src *src, uint8_t id)
{
	__ASSERT_NO_MSG(src != NULL);

	struct mpipe_element *self = &src->element;
	int ret = mpipe_element_init(self, id);

	if (ret != 0) {
		return ret;
	}

	mpipe_element_set_name(self, "src");

	mpipe_pad_init(&src->src_pad, SRC_PAD_ID, MPIPE_PAD_SRC, MPIPE_PAD_ALWAYS);
	mpipe_element_add_pad(self, &src->src_pad);

	self->object.set_property = mpipe_src_set_property;
	self->object.get_property = mpipe_src_get_property;
	self->change_state = mpipe_src_change_state;

	src->set_caps = mpipe_src_set_caps;
	src->src_pad.query_fn = mpipe_src_query;
	src->decide_buffer_pool = NULL;
	src->fill = NULL;

	return 0;
}
