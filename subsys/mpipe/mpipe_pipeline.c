/*
 * Copyright 2025-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/kernel.h>

#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/slist.h>
#include <zephyr/sys/util.h>
#include <zephyr/zbus/zbus.h>

#include <zephyr/mpipe/mpipe_bin.h>
#include <zephyr/mpipe/mpipe_buffer.h>
#include <zephyr/mpipe/mpipe_clock.h>
#include <zephyr/mpipe/mpipe_dispatch.h>
#include <zephyr/mpipe/mpipe_element.h>
#include <zephyr/mpipe/mpipe_message.h>
#include <zephyr/mpipe/mpipe_object.h>
#include <zephyr/mpipe/mpipe_pad.h>
#include <zephyr/mpipe/mpipe_pipeline.h>
#include <zephyr/mpipe/mpipe_src.h>

LOG_MODULE_REGISTER(mpipe_pipeline, CONFIG_MPIPE_LOG_LEVEL);

static int mpipe_pipeline_set_property(struct mpipe_object *obj, uint32_t key, const void *val)
{
	struct mpipe *pipeline = (struct mpipe *)obj;

	switch (key) {
	case MPIPE_PROP_PIPELINE_THREAD_PRIORITY:
		pipeline->thread.priority = (int)POINTER_TO_INT(val);
		return 0;
	default:
		LOG_ERR("Element %u: unknown property %u", obj->id, key);
		return -ENOTSUP;
	}
}

static int mpipe_pipeline_get_property(struct mpipe_object *obj, uint32_t key, void *val)
{
	struct mpipe *pipeline = (struct mpipe *)obj;

	switch (key) {
	case MPIPE_PROP_PIPELINE_THREAD_PRIORITY:
		*(int *)val = pipeline->thread.priority;
		return 0;
	default:
		LOG_ERR("Element %u: unknown property %u", obj->id, key);
		return -ENOTSUP;
	}
}

/* Each sink posts an EOS; only the last one of a run reaches the application */
static inline bool mpipe_pipeline_validate_eos(struct mpipe *p)
{
	uint32_t seen = (uint32_t)atomic_inc(&p->eos_count) + 1;

	return p->num_sinks == 0 || seen >= p->num_sinks;
}

/* Bus validator, run in the posting thread before the message is delivered */
static bool mpipe_pipeline_message_validator(const void *msg, size_t msg_size)
{
	const struct mpipe_message *m = msg;
	struct mpipe *pipeline;
	struct zbus_channel *chan;

	ARG_UNUSED(msg_size);

	if (m->origin == NULL) {
		return true;
	}

	chan = mpipe_element_get_bus_chan(m->origin);
	if (chan == NULL) {
		return true;
	}

	pipeline = zbus_chan_user_data(chan);
	if (pipeline == NULL) {
		return true;
	}

	switch (m->type) {
	case MPIPE_MESSAGE_EOS:
		return mpipe_pipeline_validate_eos(pipeline);
	default:
		/* Pass-through for all other type of messages */
		return true;
	}
}

static uint32_t mpipe_pipeline_count_sinks(struct mpipe_bin *bin)
{
	struct mpipe_object *obj;
	struct mpipe_element *element;
	uint32_t count = 0;

	SYS_DLIST_FOR_EACH_CONTAINER(&bin->children, obj, node) {
		element = (struct mpipe_element *)obj;
		if (sys_dlist_is_empty(&element->src_pads)) {
			count++;
		}
	}

	return count;
}

static void mpipe_pipeline_set_flushing(struct mpipe_bin *bin, bool flush)
{
	struct mpipe_object *obj;
	struct mpipe_element *element;
	struct mpipe_object *pad_obj;

	SYS_DLIST_FOR_EACH_CONTAINER(&bin->children, obj, node) {
		element = (struct mpipe_element *)obj;

		SYS_DLIST_FOR_EACH_CONTAINER(&element->sink_pads, pad_obj, node) {
			atomic_set(&((struct mpipe_pad *)pad_obj)->flushing, flush ? 1 : 0);
		}

		SYS_DLIST_FOR_EACH_CONTAINER(&element->src_pads, pad_obj, node) {
			atomic_set(&((struct mpipe_pad *)pad_obj)->flushing, flush ? 1 : 0);
		}
	}
}

/*
 * One buffer, never a chain, through the graph from src_pad. An element that
 * cuts several buffers out of one hands them back as a chain, which goes on
 * fragment by fragment from its src pad.
 */
static int mpipe_push_one(struct mpipe_pad *src_pad, struct net_buf *buffer)
{
	struct mpipe_pad *cur_src_pad = src_pad;
	struct mpipe_pad *next_sink_pad;
	struct mpipe_element *next_elem;
	struct net_buf *out_buf;
	sys_dnode_t *src_pad_node;
	int ret;

	while (cur_src_pad != NULL && buffer != NULL) {
		next_sink_pad = cur_src_pad->peer;

		if (next_sink_pad == NULL) {
			struct mpipe_message msg = {
				.origin = (struct mpipe_element *)cur_src_pad->object.container,
				.type = MPIPE_MESSAGE_ERROR,
				.domain = MPIPE_ERROR_FLOW,
				.code = -ENOTCONN,
			};

			LOG_ERR("Element %u: source pad has no peer",
				cur_src_pad->object.container->id);
			net_buf_unref(buffer);
			(void)mpipe_message_post(&msg);
			return -ENOTCONN;
		}

		/* Flushing: the element downstream is being torn down */
		if (atomic_get(&next_sink_pad->flushing) != 0) {
			net_buf_unref(buffer);
			return 0;
		}

		if (next_sink_pad->process_fn != NULL) {
			out_buf = NULL;

			ret = next_sink_pad->process_fn(next_sink_pad, buffer, &out_buf);
			if (ret != 0) {
				struct mpipe_element *elem =
					(struct mpipe_element *)next_sink_pad->object.container;
				struct mpipe_message msg = {
					.origin = elem,
					.type = MPIPE_MESSAGE_ERROR,
					.domain = MPIPE_ERROR_FLOW,
					.code = ret,
				};

				LOG_ERR("Element %u: process_fn failed (%d)",
					next_sink_pad->object.container->id, ret);

				/* No caller to return this to: the bus is the only way out */
				(void)mpipe_message_post(&msg);
				return ret;
			}

			if (out_buf == NULL) {
				/* Buffer consumed (by a sink or a queue element), exit the loop */
				break;
			}

			buffer = out_buf;
		}

		/* Move to the next element's first src_pad */
		next_elem = (struct mpipe_element *)next_sink_pad->object.container;
		src_pad_node = sys_dlist_peek_head(&next_elem->src_pads);
		if (src_pad_node == NULL) {
			/* Sink element reached - done */
			break;
		}
		cur_src_pad = CONTAINER_OF(src_pad_node, struct mpipe_pad, object.node);

		/* Several buffers cut out of one: each goes on alone */
		if (buffer->frags != NULL) {
			return mpipe_push_buffer(cur_src_pad, buffer);
		}
	}

	return 0;
}

int mpipe_push_buffer(struct mpipe_pad *src_pad, struct net_buf *buffer)
{
	int ret;

	if (src_pad == NULL || buffer == NULL) {
		return -EINVAL;
	}

	/*
	 * A chain is a batch of independent buffers. Each goes through the graph
	 * alone, in order, and reaches the sink before the next one is processed,
	 * so an element never sees a chain and the pools hold one buffer per
	 * stage. A failure releases the fragments not pushed yet.
	 */
	while (buffer != NULL) {
		struct net_buf *next = buffer->frags;

		buffer->frags = NULL;

		ret = mpipe_push_one(src_pad, buffer);
		if (ret != 0) {
			if (next != NULL) {
				net_buf_unref(next);
			}
			return ret;
		}

		buffer = next;
	}

	return 0;
}

/* No sink will post EOS after a failed send, so the failure has to arrive as an error */
static void mpipe_pipeline_send_eos(struct mpipe_src *src)
{
	struct mpipe_dispatch eos_event = {.type = MPIPE_DISPATCH_EOS};
	int ret = -ENOTCONN;

	if (src->src_pad.peer != NULL) {
		ret = mpipe_pad_send_event(src->src_pad.peer, &eos_event);
	}

	if (ret != 0) {
		struct mpipe_message msg = {
			.origin = &src->element,
			.type = MPIPE_MESSAGE_ERROR,
			.domain = MPIPE_ERROR_FLOW,
			.code = ret,
		};

		LOG_ERR("Element %u: failed to send EOS downstream (%d)", src->element.object.id,
			ret);
		(void)mpipe_message_post(&msg);
	}
}

/*
 * One iteration of the pipeline thread: acquire a buffer from the pool of the
 * source, let the source fill it when it has a hook for that, and push it
 * through the elements with mpipe_push_buffer().
 */
static void mpipe_pipeline_stream_once(struct mpipe *pipeline, struct mpipe_src *src,
				       uint32_t *count)
{
	struct net_buf *buffer = NULL;
	int acq_ret = 0;
	bool reached_limit = (src->num_buffers != 0 && *count == src->num_buffers);

	if (!reached_limit) {
		acq_ret = src->pool->acquire_buffer(src->pool, &buffer);
	}

	/* A pool that gives free buffers: the source puts its data in this one */
	if (!reached_limit && acq_ret == 0 && src->fill != NULL) {
		acq_ret = src->fill(src, buffer);
		if (acq_ret != 0) {
			net_buf_unref(buffer);
		}
	}

	/* A live source that had to drop what it captured: nothing to push this time */
	if (acq_ret == -EAGAIN) {
		return;
	}

	/* EOS: a playback source ran out of data, or a live source hit its limit */
	bool is_eos = reached_limit || acq_ret == -ENODATA;

	if (reached_limit || acq_ret != 0) {
		if (is_eos) {
			mpipe_pipeline_send_eos(src);
		} else if (acq_ret != -EPIPE) {
			struct mpipe_message msg = {
				.origin = &src->element,
				.type = MPIPE_MESSAGE_ERROR,
				.domain = MPIPE_ERROR_FLOW,
				.code = acq_ret,
			};

			/* Neither EOS nor a forced-stop flush (-EPIPE): a real error */
			LOG_ERR("Element %u: failed to acquire a buffer (%d)",
				src->element.object.id, acq_ret);
			(void)mpipe_message_post(&msg);
		}
		*count = 0;
		/* Self-pause: block in wait() until next resume */
		mpipe_thread_pause(&pipeline->thread);
		return;
	}
	(*count)++;

	/* Stamp buffers the source left unstamped with the running time */
	if (mpipe_buffer_get_meta(buffer)->pts == 0U) {
		mpipe_buffer_get_meta(buffer)->pts = mpipe_pipeline_running_time(pipeline);
	}

	if (mpipe_push_buffer(&src->src_pad, buffer) != 0) {
		LOG_ERR("Element %u: failed to push a buffer downstream", src->element.object.id);
		/* Fatal to the stream: stop producing so one error, not a flood */
		*count = 0;
		mpipe_thread_pause(&pipeline->thread);
	}
}

/* The source the thread drives: the first child without a sink pad */
static struct mpipe_src *mpipe_pipeline_first_src(struct mpipe_bin *bin)
{
	struct mpipe_object *obj;

	SYS_DLIST_FOR_EACH_CONTAINER(&bin->children, obj, node) {
		struct mpipe_element *element = (struct mpipe_element *)obj;

		if (sys_dlist_is_empty(&element->sink_pads)) {
			return (struct mpipe_src *)element;
		}
	}

	return NULL;
}

static void mpipe_pipeline_thread_func(void *p1, void *p2, void *p3)
{
	struct mpipe *pipeline = p1;
	struct mpipe_src *src = mpipe_pipeline_first_src(&pipeline->bin);
	uint32_t count = 0;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	if (src == NULL || src->pool == NULL || src->pool->acquire_buffer == NULL) {
		struct mpipe_message msg = {
			.origin = &pipeline->bin.element,
			.type = MPIPE_MESSAGE_ERROR,
			.domain = MPIPE_ERROR_FAILED,
			.code = -ENOENT,
		};

		/* The application waits for EOS or an error: neither would come */
		LOG_ERR("Element %u: the pipeline has no source with a buffer pool",
			pipeline->bin.element.object.id);
		(void)mpipe_message_post(&msg);
		return;
	}

	while (mpipe_thread_wait(&pipeline->thread) == 0) {
		mpipe_pipeline_stream_once(pipeline, src, &count);
	}

	LOG_DBG("Pipeline thread exiting");
}

/*
 * Stop the pipeline thread and wait until it has exited, so that no element
 * changes state while the thread is still inside it.
 *
 * If the thread is blocked in acquire_buffer() of the source, stopping the
 * pool of the source makes that call return. If the thread is inside
 * mpipe_push_buffer(), the flushing flag of the pads makes it free the buffer
 * and return. If the thread is blocked inside an element, because a queue holds
 * the buffers it waits for, MPIPE_DISPATCH_FLUSH_START makes the queue free
 * them.
 *
 * The source stops its pool again in its own state change, which then does
 * nothing.
 */
static int mpipe_pipeline_stop_streaming(struct mpipe *pipeline)
{
	struct mpipe_src *src = mpipe_pipeline_first_src(&pipeline->bin);
	int ret;

	if (src != NULL && src->pool != NULL) {
		ret = mpipe_buffer_pool_stop(src->pool);
		if (ret != 0) {
			LOG_ERR("Element %u: failed to stop the buffer pool (%d)",
				src->element.object.id, ret);
			return ret;
		}
	}

	if (src != NULL && src->src_pad.peer != NULL) {
		struct mpipe_dispatch flush_start = {.type = MPIPE_DISPATCH_FLUSH_START};

		/* An element that does not know the event only stops it from going further */
		(void)mpipe_pad_send_event(src->src_pad.peer, &flush_start);
	}

	return mpipe_thread_join(&pipeline->thread, K_FOREVER);
}

static int mpipe_pipeline_change_state(struct mpipe_element *element,
				       enum mpipe_state_change transition)
{
	struct mpipe *pipeline = (struct mpipe *)element;
	int ret;

	/* Going down, the pipeline thread stops before the children change state */
	switch (transition) {
	case MPIPE_STATE_CHANGE_PLAYING_TO_PAUSED:
		/* A pause keeps the queued buffers: nothing is flushed or joined */
		pipeline->stream_time = mpipe_clock_get_time(pipeline->clock) - pipeline->base_time;
		mpipe_thread_pause(&pipeline->thread);
		break;
	case MPIPE_STATE_CHANGE_PAUSED_TO_READY:
		/* From now on mpipe_push_buffer() frees a buffer instead of passing it on */
		mpipe_pipeline_set_flushing(&pipeline->bin, true);
		ret = mpipe_pipeline_stop_streaming(pipeline);
		if (ret != 0) {
			return ret;
		}
		break;
	default:
		break;
	}

	/* Children state change: UP = sink-to-source, DOWN = source-to-sink */
	ret = mpipe_bin_change_state_func(element, transition);
	if (ret != 0) {
		return ret;
	}

	if (transition == MPIPE_STATE_CHANGE_PAUSED_TO_READY) {
		/* Reset EOS counter for a clean re-run. */
		atomic_set(&pipeline->eos_count, 0);
	}

	/* Going up, the children are ready before the thread produces anything */
	switch (transition) {
	case MPIPE_STATE_CHANGE_READY_TO_PAUSED:
		/* Clear the flushing flag of the pads so buffers can flow again */
		mpipe_pipeline_set_flushing(&pipeline->bin, false);

		/* Create the thread but do not start it (K_FOREVER) */
		if (mpipe_thread_create(&pipeline->thread, mpipe_pipeline_thread_func, element,
					NULL, NULL, pipeline->thread.priority, K_FOREVER) == NULL) {
			LOG_ERR("Element %u: failed to create the pipeline thread",
				element->object.id);
			/* The children went up: bring them back, the pipeline stays READY */
			(void)mpipe_bin_change_state_func(element,
							  MPIPE_STATE_CHANGE_PAUSED_TO_READY);
			return -EAGAIN;
		}

		/* Arm the EOS folding before the thread can produce one */
		pipeline->num_sinks = mpipe_pipeline_count_sinks(&pipeline->bin);
		atomic_set(&pipeline->eos_count, 0);

		/* The running time restarts from zero on the next PLAYING */
		pipeline->stream_time = 0;
		break;

	case MPIPE_STATE_CHANGE_PAUSED_TO_PLAYING:
		/*
		 * The running time resumes where it froze: shift the base so
		 * that (now - base_time) continues from stream_time.
		 */
		pipeline->base_time = mpipe_clock_get_time(pipeline->clock) - pipeline->stream_time;
		mpipe_thread_resume(&pipeline->thread);
		break;
	default:
		break;
	}

	LOG_DBG("Pipeline id %u has changed state to %u", element->object.id,
		MPIPE_STATE_TRANSITION_NEXT(transition));

	return 0;
}

int mpipe_pipeline_init(struct mpipe *pipe, uint8_t id)
{
	__ASSERT_NO_MSG(pipe != NULL);

	struct mpipe_element *self = &pipe->bin.element;
	int ret = mpipe_bin_init(&pipe->bin, id);

	if (ret != 0) {
		return ret;
	}

	mpipe_element_set_name(self, "pipeline");

	/* Initialize base class */
	self->change_state = mpipe_pipeline_change_state;
	self->object.set_property = mpipe_pipeline_set_property;
	self->object.get_property = mpipe_pipeline_get_property;

	/* Default thread priority; caller may override before the first play. */
	pipe->thread.priority = CONFIG_MPIPE_THREAD_DEFAULT_PRIORITY;

	pipe->clock = mpipe_clock_monotonic();
	pipe->base_time = 0;
	pipe->stream_time = 0;

	/* Only the pipeline knows how many sinks a run must hear from */
	return mpipe_bin_set_bus_validator(&pipe->bin, mpipe_pipeline_message_validator, pipe);
}

int mpipe_pipeline_set_clock(struct mpipe *pipe, struct mpipe_clock *clock)
{
	if (pipe == NULL || clock == NULL) {
		return -EINVAL;
	}

	pipe->clock = clock;
	pipe->base_time = 0;
	pipe->stream_time = 0;

	return 0;
}

uint64_t mpipe_pipeline_running_time(struct mpipe *pipe)
{
	if (pipe == NULL) {
		return 0;
	}

	if (pipe->bin.element.current_state == MPIPE_STATE_PLAYING) {
		return mpipe_clock_get_time(pipe->clock) - pipe->base_time;
	}

	return pipe->stream_time;
}

uint64_t mpipe_pipeline_running_time_at(struct mpipe *pipe, uint64_t uptime_us)
{
	uint64_t now_rt = mpipe_pipeline_running_time(pipe);
	uint64_t now_up = k_ticks_to_us_floor64((uint64_t)k_uptime_ticks());
	uint64_t age;

	if (pipe == NULL || uptime_us > now_up) {
		return 0;
	}

	/* An instant older than the run has no running time */
	age = now_up - uptime_us;

	return (age < now_rt) ? now_rt - age : 0;
}

struct mpipe *mpipe_pipeline_from_element(struct mpipe_element *element)
{
	struct mpipe_object *obj;

	if (element == NULL) {
		return NULL;
	}

	obj = &element->object;
	if (obj->container == NULL) {
		return NULL;
	}

	while (obj->container != NULL) {
		obj = obj->container;
	}

	return (struct mpipe *)obj;
}
