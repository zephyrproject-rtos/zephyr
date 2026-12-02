/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <zephyr/mpipe/mpipe_dispatch.h>
#include <zephyr/mpipe/mpipe_element.h>
#include <zephyr/mpipe/mpipe_message.h>
#include <zephyr/mpipe/mpipe_pad.h>
#include <zephyr/mpipe/mpipe_pipeline.h>
#include <zephyr/mpipe/base/mpipe_queue.h>

LOG_MODULE_REGISTER(mpipe_queue, CONFIG_MPIPE_LOG_LEVEL);

/* Enqueued to signal end of stream once the buffers ahead of it are pushed */
static uint8_t eos_sentinel;

/* Enqueued to unblock k_msgq_get() on pause; the thread skips it */
static uint8_t pause_sentinel;

static int mpipe_queue_get_property(struct mpipe_object *obj, uint32_t id, void *val)
{
	struct mpipe_queue *queue = (struct mpipe_queue *)obj;

	switch (id) {
	case MPIPE_PROP_BASE_QUEUE_SIZE:
		*(uint8_t *)val = queue->size;
		return 0;
	case MPIPE_PROP_BASE_QUEUE_THREAD_PRIORITY:
		*(int *)val = queue->thread.priority;
		return 0;
	case MPIPE_PROP_BASE_QUEUE_LEAK:
		*(enum mpipe_base_queue_leak *)val = queue->leak;
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int mpipe_queue_set_property(struct mpipe_object *obj, uint32_t id, const void *val)
{
	struct mpipe_queue *queue = (struct mpipe_queue *)obj;

	switch (id) {
	case MPIPE_PROP_BASE_QUEUE_SIZE: {
		uint8_t size = *(const uint8_t *)val;

		if (!IN_RANGE(size, 1, CONFIG_MPIPE_BASE_QUEUE_MAX_SIZE)) {
			LOG_ERR("Element %u: size %u is out of range [1 %u]", obj->id, size,
				CONFIG_MPIPE_BASE_QUEUE_MAX_SIZE);
			return -EINVAL;
		}

		queue->size = size;
		return 0;
	}
	case MPIPE_PROP_BASE_QUEUE_THREAD_PRIORITY:
		queue->thread.priority = *(const int *)val;
		return 0;
	case MPIPE_PROP_BASE_QUEUE_LEAK: {
		enum mpipe_base_queue_leak leak = *(const enum mpipe_base_queue_leak *)val;

		if (leak != MPIPE_BASE_QUEUE_LEAK_NONE && leak != MPIPE_BASE_QUEUE_LEAK_OLDEST &&
		    leak != MPIPE_BASE_QUEUE_LEAK_NEWEST) {
			return -EINVAL;
		}

		queue->leak = leak;
		return 0;
	}
	default:
		return -ENOTSUP;
	}
}

/*
 * From now on the processing function frees what it is given. A producer that
 * waits for a slot is released and frees its buffer too.
 */
static void mpipe_queue_start_flushing(struct mpipe_queue *queue)
{
	atomic_set(&queue->flushing, 1);
	k_sem_reset(&queue->free_slots);
}

/*
 * Free the buffers that the queue holds. The pause sentinel is put back: the
 * queue thread needs it to return from k_msgq_get() and to park.
 */
static void mpipe_queue_drop_buffers(struct mpipe_queue *queue)
{
	void *pause_ptr = &pause_sentinel;
	bool had_pause = false;
	void *entry;

	while (k_msgq_get(&queue->msgq, &entry, K_NO_WAIT) == 0) {
		if (entry == (void *)&pause_sentinel) {
			had_pause = true;
		} else if (entry != (void *)&eos_sentinel) {
			net_buf_unref(entry);
			k_sem_give(&queue->free_slots);
		}
	}

	if (had_pause) {
		(void)k_msgq_put(&queue->msgq, &pause_ptr, K_NO_WAIT);
	}
}

static int mpipe_queue_process_fn(struct mpipe_pad *pad, struct net_buf *in_buf,
				  struct net_buf **out_buf)
{
	struct mpipe_queue *queue = (struct mpipe_queue *)pad->object.container;
	int ret;

	/* Flushing on teardown: drop, so a released producer does not block again */
	if (atomic_get(&queue->flushing) != 0) {
		net_buf_unref(in_buf);
		*out_buf = NULL;
		return 0;
	}

	*out_buf = NULL;

	if (queue->leak == MPIPE_BASE_QUEUE_LEAK_NONE) {
		/* Wait for one of the size slots; a flush ends the wait with an error */
		ret = k_sem_take(&queue->free_slots, K_FOREVER);
		if (ret != 0) {
			net_buf_unref(in_buf);
			return 0;
		}

		/* A slot was taken, so the message queue has room for the buffer */
		if (atomic_get(&queue->flushing) != 0 ||
		    k_msgq_put(&queue->msgq, &in_buf, K_NO_WAIT) != 0) {
			k_sem_give(&queue->free_slots);
			net_buf_unref(in_buf);
		}

		return 0;
	}

	/* Leaking bounds at size: the two spare msgq slots belong to the sentinels */
	if (queue->leak == MPIPE_BASE_QUEUE_LEAK_NEWEST &&
	    k_msgq_num_used_get(&queue->msgq) >= queue->size) {
		net_buf_unref(in_buf);
		return 0;
	}

	while (k_msgq_num_used_get(&queue->msgq) >= queue->size) {
		struct net_buf *oldest;

		if (k_msgq_get(&queue->msgq, &oldest, K_NO_WAIT) != 0) {
			break;
		}

		/* Sentinels are never dropped: put one back where it was and stop making room */
		if (oldest == (void *)&eos_sentinel || oldest == (void *)&pause_sentinel) {
			(void)k_msgq_put_front(&queue->msgq, &oldest);
			break;
		}

		net_buf_unref(oldest);
	}

	ret = k_msgq_put(&queue->msgq, &in_buf, K_NO_WAIT);
	if (ret != 0) {
		net_buf_unref(in_buf);
	}

	return 0;
}

static int mpipe_queue_sink_event_fn(struct mpipe_pad *pad, struct mpipe_dispatch *event)
{
	struct mpipe_queue *queue = (struct mpipe_queue *)pad->object.container;
	int ret;

	switch (event->type) {
	case MPIPE_DISPATCH_EOS: {
		void *eos_ptr = &eos_sentinel;

		/* Drop EOS if flushing (teardown); nothing downstream needs it. */
		if (atomic_get(&queue->flushing) != 0) {
			return 0;
		}

		ret = k_msgq_put(&queue->msgq, &eos_ptr, K_FOREVER);
		if (ret != 0) {
			/* Only a purge fails a K_FOREVER put; treat the EOS as consumed */
			return 0;
		}

		return ret;
	}
	case MPIPE_DISPATCH_FLUSH_START:
		mpipe_queue_start_flushing(queue);
		mpipe_queue_drop_buffers(queue);

		if (queue->transform.src_pad.peer == NULL) {
			return -ENOTCONN;
		}

		return mpipe_pad_send_event(queue->transform.src_pad.peer, event);
	case MPIPE_DISPATCH_BUFFER_POOL:
		/* The queue has no pool to start: it holds the buffers of others */
		if (queue->transform.src_pad.peer == NULL) {
			return -ENOTCONN;
		}

		return mpipe_pad_send_event(queue->transform.src_pad.peer, event);
	case MPIPE_DISPATCH_CAPS: {
		struct mpipe_structure *caps = event->caps;
		struct mpipe_pad *peer = queue->transform.src_pad.peer;

		if (peer == NULL) {
			return -ENOTCONN;
		}

		/* An event carrying no capability is informational: just forward */
		if (caps == NULL) {
			return mpipe_pad_send_event(peer, event);
		}

		if (mpipe_structure_is_empty(caps)) {
			return -EINVAL;
		}

		ret = queue->transform.set_caps(&queue->transform, MPIPE_PAD_SINK, caps);
		if (ret == 0) {
			ret = queue->transform.set_caps(&queue->transform, MPIPE_PAD_SRC, caps);
		}

		if (ret != 0) {
			return ret;
		}

		return mpipe_pad_send_event(peer, event);
	}
	default:
		return -ENOTSUP;
	}
}

/*
 * A queue holds up to its size in buffers between the thread that fills it
 * and the one that drains it, so whoever provides the buffers must have that
 * many more to spare. The proposal from downstream passes through with the
 * queue's size added; the queue itself offers no pool.
 */
static int mpipe_queue_decide_buffer_pool(struct mpipe_transform *self,
					  struct mpipe_dispatch *query)
{
	struct mpipe_queue *queue = (struct mpipe_queue *)self;

	queue->downstream_pool = query->pool;
	queue->downstream_cfg = (query->pool != NULL) ? query->pool->config : query->pool_cfg;

	return 0;
}

static int mpipe_queue_propose_buffer_pool(struct mpipe_transform *self,
					   struct mpipe_dispatch *query)
{
	struct mpipe_queue *queue = (struct mpipe_queue *)self;
	struct mpipe_buffer_pool_config cfg = queue->downstream_cfg;

	cfg.min_buffers = (uint8_t)MIN((uint32_t)cfg.min_buffers + queue->size, UINT8_MAX);

	if (queue->downstream_pool != NULL) {
		int ret = mpipe_buffer_pool_set_config(queue->downstream_pool, &cfg);

		if (ret != 0) {
			LOG_WRN("Element %u: the proposed pool refused %u more buffers (%d)",
				self->element.object.id, queue->size, ret);
		}

		/* The pool's own config is the proposal, accepted or not */
		query->pool = queue->downstream_pool;
		query->pool_cfg = queue->downstream_pool->config;
	} else {
		query->pool_cfg = cfg;
	}

	return 0;
}

static void mpipe_queue_thread_func(void *p1, void *p2, void *p3)
{
	struct mpipe_queue *queue = p1;
	struct net_buf *buffer;
	int ret;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (mpipe_thread_wait(&queue->thread) == 0) {
		ret = k_msgq_get(&queue->msgq, &buffer, K_FOREVER);
		if (ret != 0) {
			LOG_DBG("Failed to get buffer from queue (%d)", ret);
			break;
		}

		if (buffer == (void *)&pause_sentinel) {
			LOG_DBG("Pause sentinel dequeued");
			continue;
		}

		if (buffer == (void *)&eos_sentinel) {
			struct mpipe_dispatch eos = {.type = MPIPE_DISPATCH_EOS};

			LOG_DBG("EOS sentinel dequeued, sending EOS downstream");
			ret = (queue->transform.src_pad.peer != NULL)
				      ? mpipe_pad_send_event(queue->transform.src_pad.peer, &eos)
				      : -ENOTCONN;
			if (ret != 0) {
				struct mpipe_message msg = {
					.origin = &queue->transform.element,
					.type = MPIPE_MESSAGE_ERROR,
					.domain = MPIPE_ERROR_FLOW,
					.code = ret,
				};

				LOG_ERR("Element %u: failed to send EOS downstream (%d)",
					queue->transform.element.object.id, ret);

				/* No sink behind this queue will post EOS now: report an error */
				(void)mpipe_message_post(&msg);
			}
			continue;
		}

		/* The buffer has left the queue: its slot is free for the producer */
		k_sem_give(&queue->free_slots);

		if (mpipe_push_buffer(&queue->transform.src_pad, buffer) != 0) {
			/* Fatal to the stream: stop forwarding so one error, not a flood */
			mpipe_thread_pause(&queue->thread);
		}
	}

	LOG_DBG("Queue thread exiting");
}

static int mpipe_queue_change_state(struct mpipe_element *element,
				    enum mpipe_state_change transition)
{
	struct mpipe_queue *queue = (struct mpipe_queue *)element;
	void *pause_ptr = &pause_sentinel;

	switch (transition) {
	case MPIPE_STATE_CHANGE_READY_TO_PAUSED:
		/* Apply the configured size; two extra slots hold the sentinels */
		k_msgq_init(&queue->msgq, queue->msgq_buffer, sizeof(void *), queue->size + 2);
		k_sem_init(&queue->free_slots, queue->size, queue->size);

		atomic_set(&queue->flushing, 0);
		if (mpipe_thread_create(&queue->thread, mpipe_queue_thread_func, queue, NULL, NULL,
					queue->thread.priority, K_FOREVER) == NULL) {
			LOG_ERR("Element %u: failed to create the queue thread",
				element->object.id);
			return -EAGAIN;
		}
		break;
	case MPIPE_STATE_CHANGE_PAUSED_TO_PLAYING:
		atomic_set(&queue->flushing, 0);
		mpipe_thread_resume(&queue->thread);
		break;
	case MPIPE_STATE_CHANGE_PLAYING_TO_PAUSED:
		/* The pause sentinel unblocks k_msgq_get(); the thread then parks in wait() */
		mpipe_thread_pause(&queue->thread);
		k_msgq_put(&queue->msgq, &pause_ptr, K_NO_WAIT);
		break;
	case MPIPE_STATE_CHANGE_PAUSED_TO_READY: {
		struct net_buf *buffer;

		/* Flush before joining: a producer that waits for a slot is released */
		mpipe_queue_start_flushing(queue);
		mpipe_thread_join(&queue->thread, K_FOREVER);

		while (k_msgq_get(&queue->msgq, &buffer, K_NO_WAIT) == 0) {
			if (buffer != (void *)&eos_sentinel && buffer != (void *)&pause_sentinel) {
				net_buf_unref(buffer);
			}
		}
		break;
	}
	default:
		break;
	}

	return mpipe_transform_change_state(element, transition);
}

int mpipe_queue_init(struct mpipe_queue *queue, uint8_t id)
{
	__ASSERT_NO_MSG(queue != NULL);

	struct mpipe_element *self = &queue->transform.element;
	int ret = mpipe_transform_init(&queue->transform, id);

	if (ret != 0) {
		return ret;
	}

	mpipe_element_set_name(self, "queue");

	self->object.set_property = mpipe_queue_set_property;
	self->object.get_property = mpipe_queue_get_property;
	self->change_state = mpipe_queue_change_state;

	queue->transform.sink_pad.process_fn = mpipe_queue_process_fn;
	queue->transform.sink_pad.event_fn = mpipe_queue_sink_event_fn;
	queue->transform.decide_buffer_pool = mpipe_queue_decide_buffer_pool;
	queue->transform.propose_buffer_pool = mpipe_queue_propose_buffer_pool;
	queue->downstream_pool = NULL;
	queue->size = CONFIG_MPIPE_BASE_QUEUE_MAX_SIZE;
	queue->leak = MPIPE_BASE_QUEUE_LEAK_NONE;

	/* Default thread priority; caller may override before the first play. */
	queue->thread.priority = CONFIG_MPIPE_THREAD_DEFAULT_PRIORITY;

	/* Sized for the default; READY -> PAUSED applies the configured size */
	k_msgq_init(&queue->msgq, queue->msgq_buffer, sizeof(void *), queue->size + 2);
	k_sem_init(&queue->free_slots, queue->size, queue->size);

	return 0;
}
