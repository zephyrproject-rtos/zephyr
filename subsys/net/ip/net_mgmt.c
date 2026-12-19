/*
 * Copyright (c) 2016 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_mgmt, CONFIG_NET_MGMT_EVENT_LOG_LEVEL);

#include <zephyr/kernel.h>
#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>

#include <zephyr/sys/util.h>
#include <zephyr/sys/slist.h>
#include <zephyr/sys/memref.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/debug/stack.h>

#include "net_private.h"

struct mgmt_event_entry {
#if defined(CONFIG_NET_MGMT_EVENT_INFO)
#if defined(CONFIG_NET_MGMT_EVENT_QUEUE)
	uint8_t info[NET_EVENT_INFO_MAX_SIZE];
#else
	const void *info;
#endif /* CONFIG_NET_MGMT_EVENT_QUEUE */
	size_t info_length;
#endif /* CONFIG_NET_MGMT_EVENT_INFO */
#ifdef CONFIG_NET_MGMT_EVENT_OWNED_INFO
	void *owned_info;
#endif
	uint64_t event;
	struct net_if *iface;
};

BUILD_ASSERT((sizeof(struct mgmt_event_entry) % sizeof(uint32_t)) == 0,
	     "The structure must be a multiple of sizeof(uint32_t)");

struct mgmt_event_wait {
	struct k_sem sync_call;
	struct net_if *iface;
#ifdef CONFIG_NET_MGMT_EVENT_INFO
	/* Buffer the event info is copied to before the waiter is woken */
	void *info_buf;
	size_t info_buf_len;
#endif /* CONFIG_NET_MGMT_EVENT_INFO */
};

static K_MUTEX_DEFINE(net_mgmt_callback_lock);

/* Thread running callbacks, written with net_mgmt_callback_lock held */
static atomic_ptr_t callback_thread;

#if defined(CONFIG_NET_MGMT_EVENT_THREAD)
K_KERNEL_STACK_DEFINE(mgmt_stack, CONFIG_NET_MGMT_EVENT_STACK_SIZE);

static struct k_work_q mgmt_work_q_obj;
#endif

static uint64_t global_event_mask;
static sys_slist_t event_callbacks = SYS_SLIST_STATIC_INIT(&event_callbacks);

/* Forward declaration for the actual caller */
static void mgmt_run_callbacks(const struct mgmt_event_entry * const mgmt_event);

#if defined(CONFIG_NET_MGMT_EVENT_QUEUE)

static K_MUTEX_DEFINE(net_mgmt_event_lock);
static K_CONDVAR_DEFINE(event_queue_space);
/* event structure used to prevent increasing the stack usage on the caller thread */
static struct mgmt_event_entry new_event;
K_MSGQ_DEFINE_STATIC_TYPE(event_msgq, struct mgmt_event_entry, CONFIG_NET_MGMT_EVENT_QUEUE_SIZE);

/* The work queue that delivers the events */
static struct k_work_q *mgmt_work_q_get(void)
{
#if defined(CONFIG_NET_MGMT_EVENT_NET_WORKQUEUE)
	return net_work_queue_get();
#elif defined(CONFIG_NET_MGMT_EVENT_SYSTEM_WORKQUEUE)
	return &k_sys_work_q;
#else
	return &mgmt_work_q_obj;
#endif
}

static void mgmt_event_work_handler(struct k_work *work);
static K_WORK_DEFINE(mgmt_work, mgmt_event_work_handler);
/* The producer or worker holds net_mgmt_event_lock when changing this flag. */
static bool mgmt_work_scheduled;

/* Last event dequeued by the active worker. */
static bool mgmt_current_event_valid;
static uint64_t mgmt_current_event;

/* Called with net_mgmt_event_lock held. */
static bool mgmt_event_queue_ready(uint64_t event, bool owned)
{
	struct k_work_q *work_q = mgmt_work_q_get();
	k_timepoint_t end = sys_timepoint_calc(K_MSEC(CONFIG_NET_MGMT_EVENT_QUEUE_TIMEOUT));

	do {
		/* A later notification can schedule ordinary events queued before startup. */
		if (!mgmt_work_scheduled) {
			mgmt_work_scheduled = k_work_submit_to_queue(work_q, &mgmt_work) >= 0;
			if (!mgmt_work_scheduled && owned) {
				NET_WARN("Cannot schedule event 0x%" PRIx64, event);
				return false;
			}
		}

		if (k_msgq_num_free_get(&event_msgq) > 0U) {
			return true;
		}

		/* The queue cannot make room while its own thread is waiting. */
		if (k_work_queue_thread_get(work_q) == k_current_get()) {
			break;
		}

		/* Let the worker dequeue while this producer waits for space. */
	} while (k_condvar_wait(&event_queue_space, &net_mgmt_event_lock,
				sys_timepoint_timeout(end)) == 0);

	NET_WARN("Failure to push event (0x%" PRIx64 "), "
		 "worker event (0x%" PRIx64 ", %s), "
		 "try increasing the 'CONFIG_NET_MGMT_EVENT_QUEUE_SIZE' "
		 "or 'CONFIG_NET_MGMT_EVENT_QUEUE_TIMEOUT' options.",
		 event, mgmt_current_event_valid ? mgmt_current_event : 0,
		 mgmt_current_event_valid ? "valid" : "none");
	return false;
}

static bool mgmt_push_event(uint64_t mgmt_event, struct net_if *iface, const void *info,
			    size_t length, void *owned_info)
{
	bool queued;

#ifdef CONFIG_NET_MGMT_EVENT_INFO
	if (info != NULL && length > NET_EVENT_INFO_MAX_SIZE) {
		NET_ERR("Event 0x%" PRIx64 " info length %zu > max size %zu", mgmt_event, length,
			NET_EVENT_INFO_MAX_SIZE);
		return false;
	}
#else
	ARG_UNUSED(info);
	ARG_UNUSED(length);
#endif

	(void)k_mutex_lock(&net_mgmt_event_lock, K_FOREVER);

	if (!mgmt_event_queue_ready(mgmt_event, owned_info != NULL)) {
		(void)k_mutex_unlock(&net_mgmt_event_lock);
		return false;
	}

	memset(&new_event, 0, sizeof(new_event));
#ifdef CONFIG_NET_MGMT_EVENT_INFO
	if (info != NULL && length != 0U) {
		memcpy(new_event.info, info, length);
		new_event.info_length = length;
	}
#endif
#ifdef CONFIG_NET_MGMT_EVENT_OWNED_INFO
	if (owned_info != NULL) {
		new_event.owned_info = owned_info;
		new_event.info_length = length;
	}
#endif
	new_event.event = mgmt_event;
	new_event.iface = iface;
	queued = k_msgq_put(&event_msgq, &new_event, K_NO_WAIT) == 0;

	(void)k_mutex_unlock(&net_mgmt_event_lock);
	return queued;
}

static bool mgmt_pop_event(struct mgmt_event_entry *event)
{
	bool pending;

	(void)k_mutex_lock(&net_mgmt_event_lock, K_FOREVER);
	pending = k_msgq_get(&event_msgq, event, K_NO_WAIT) == 0;
	if (pending) {
		mgmt_current_event = event->event;
		/* An owned event can be rejected without using the available slot. */
		if (k_msgq_num_free_get(&event_msgq) == 1U) {
			(void)k_condvar_broadcast(&event_queue_space);
		}
	} else {
		mgmt_work_scheduled = false;
	}
	mgmt_current_event_valid = pending;
	(void)k_mutex_unlock(&net_mgmt_event_lock);

	return pending;
}

static void mgmt_event_work_handler(struct k_work *work)
{
	struct mgmt_event_entry mgmt_event;

	ARG_UNUSED(work);

	while (mgmt_pop_event(&mgmt_event)) {
		NET_DBG("Handling events, forwarding it relevantly");

		mgmt_run_callbacks(&mgmt_event);

		/* forcefully give up our timeslot, to give time to the callback */
		k_yield();
	}
}

#else

static bool mgmt_push_event(uint64_t event, struct net_if *iface, const void *info, size_t length,
			    void *owned_info)
{
#ifndef CONFIG_NET_MGMT_EVENT_INFO
	ARG_UNUSED(info);
	ARG_UNUSED(length);
#endif /* CONFIG_NET_MGMT_EVENT_INFO */
#ifndef CONFIG_NET_MGMT_EVENT_OWNED_INFO
	ARG_UNUSED(owned_info);
#endif
	const struct mgmt_event_entry mgmt_event = {
#if defined(CONFIG_NET_MGMT_EVENT_INFO)
		.info = info,
		.info_length = length,
#endif /* CONFIG_NET_MGMT_EVENT_INFO */
#ifdef CONFIG_NET_MGMT_EVENT_OWNED_INFO
		.owned_info = owned_info,
#endif
		.event = event,
		.iface = iface,
	};

	mgmt_run_callbacks(&mgmt_event);
	return true;
}

#endif /* CONFIG_NET_MGMT_EVENT_QUEUE */

static inline void mgmt_add_event_mask(uint64_t event_mask)
{
	global_event_mask |= event_mask;
}

static inline void mgmt_rebuild_global_event_mask(void)
{
	struct net_mgmt_event_callback *cb, *tmp;

	global_event_mask = 0U;

	STRUCT_SECTION_FOREACH(net_mgmt_event_static_handler, it) {
		mgmt_add_event_mask(it->event_mask);
	}

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&event_callbacks, cb, tmp, node) {
		mgmt_add_event_mask(cb->event_mask);
	}
}

static inline bool mgmt_is_event_handled(uint64_t mgmt_event)
{
	return (((NET_MGMT_GET_LAYER(mgmt_event) &
		  NET_MGMT_GET_LAYER(global_event_mask)) ==
		 NET_MGMT_GET_LAYER(mgmt_event)) &&
		((NET_MGMT_GET_LAYER_CODE(mgmt_event) &
		  NET_MGMT_GET_LAYER_CODE(global_event_mask)) ==
		 NET_MGMT_GET_LAYER_CODE(mgmt_event)) &&
		((NET_MGMT_GET_COMMAND(mgmt_event) &
		  NET_MGMT_GET_COMMAND(global_event_mask)) ==
		 NET_MGMT_GET_COMMAND(mgmt_event)));
}

#ifdef CONFIG_NET_MGMT_EVENT_INFO
static bool mgmt_event_has_owned_info(const struct mgmt_event_entry *event)
{
#ifdef CONFIG_NET_MGMT_EVENT_OWNED_INFO
	return event->owned_info != NULL;
#else
	ARG_UNUSED(event);
	return false;
#endif
}

static const void *mgmt_event_info(const struct mgmt_event_entry *event)
{
#ifdef CONFIG_NET_MGMT_EVENT_OWNED_INFO
	if (mgmt_event_has_owned_info(event)) {
		return event->owned_info;
	}
#endif
	return event->info;
}

/* Called with net_mgmt_callback_lock held and before the waiter is woken,
 * so the waiter cannot return while its buffer is written.
 */
static void mgmt_event_wait_copy_info(struct mgmt_event_wait *sync_data,
				      struct net_mgmt_event_callback *cb, bool owned)
{
	if (sync_data->info_buf != NULL) {
		if (cb->info != NULL) {
			memcpy(sync_data->info_buf, cb->info,
			       MIN(cb->info_length, sync_data->info_buf_len));
		}

		cb->info = NULL;
	} else if (owned || IS_ENABLED(CONFIG_NET_MGMT_EVENT_QUEUE)) {
		/* The payload can be released or the queued event reused before
		 * the waiter reads it.
		 */
		cb->info = NULL;
		cb->info_length = 0;
	}
}
#endif /* CONFIG_NET_MGMT_EVENT_INFO */

static inline void mgmt_run_slist_callbacks(const struct mgmt_event_entry * const mgmt_event)
{
	struct net_mgmt_event_callback *cb, *tmp;

	/* Readable layer code is starting from 1, thus the increment */
	NET_DBG("Event layer 0x%" PRIx64 " code 0x%" PRIx64 " cmd 0x%" PRIx64,
		NET_MGMT_GET_LAYER(mgmt_event->event) + 1,
		NET_MGMT_GET_LAYER_CODE(mgmt_event->event),
		NET_MGMT_GET_COMMAND(mgmt_event->event));

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&event_callbacks, cb, tmp, node) {
		bool synchronous = NET_MGMT_EVENT_SYNCHRONOUS(cb->event_mask);

		if (!(NET_MGMT_GET_LAYER(mgmt_event->event) ==
		      NET_MGMT_GET_LAYER(cb->event_mask)) ||
		    !(NET_MGMT_GET_LAYER_CODE(mgmt_event->event) ==
		      NET_MGMT_GET_LAYER_CODE(cb->event_mask)) ||
		    (NET_MGMT_GET_COMMAND(mgmt_event->event) &&
		     NET_MGMT_GET_COMMAND(cb->event_mask) &&
		     !(NET_MGMT_GET_COMMAND(mgmt_event->event) &
		       NET_MGMT_GET_COMMAND(cb->event_mask)))) {
			continue;
		}

#ifdef CONFIG_NET_MGMT_EVENT_INFO
		if (mgmt_event->info_length != 0U) {
			cb->info = mgmt_event_info(mgmt_event);
			cb->info_length = mgmt_event->info_length;
		} else {
			cb->info = NULL;
			cb->info_length = 0;
		}
#endif /* CONFIG_NET_MGMT_EVENT_INFO */

		if (synchronous) {
			struct mgmt_event_wait *sync_data =
				CONTAINER_OF(cb->sync_call,
					     struct mgmt_event_wait, sync_call);

			if (sync_data->iface &&
			    sync_data->iface != mgmt_event->iface) {
				continue;
			}

			NET_DBG("Unlocking %p synchronous call", cb);

			cb->raised_event = mgmt_event->event;
			sync_data->iface = mgmt_event->iface;
#ifdef CONFIG_NET_MGMT_EVENT_INFO
			mgmt_event_wait_copy_info(sync_data, cb,
						  mgmt_event_has_owned_info(mgmt_event));
#endif /* CONFIG_NET_MGMT_EVENT_INFO */

			(void)sys_slist_find_and_remove(&event_callbacks, &cb->node);

			k_sem_give(cb->sync_call);
		} else {
			NET_DBG("Running callback %p : %p",
				cb, cb->handler);

			cb->handler(cb, mgmt_event->event, mgmt_event->iface);
		}
	}

#ifdef CONFIG_NET_DEBUG_MGMT_EVENT_STACK
	log_stack_usage(mgmt_work_q_get()->thread_id);
#endif
}

static inline void mgmt_run_static_callbacks(const struct mgmt_event_entry * const mgmt_event)
{
	STRUCT_SECTION_FOREACH(net_mgmt_event_static_handler, it) {
		if (!(NET_MGMT_GET_LAYER(mgmt_event->event) ==
		      NET_MGMT_GET_LAYER(it->event_mask)) ||
		    !(NET_MGMT_GET_LAYER_CODE(mgmt_event->event) ==
		      NET_MGMT_GET_LAYER_CODE(it->event_mask)) ||
		    (NET_MGMT_GET_COMMAND(mgmt_event->event) &&
		     NET_MGMT_GET_COMMAND(it->event_mask) &&
		     !(NET_MGMT_GET_COMMAND(mgmt_event->event) &
		       NET_MGMT_GET_COMMAND(it->event_mask)))) {
			continue;
		}

		it->handler(mgmt_event->event, mgmt_event->iface,
#ifdef CONFIG_NET_MGMT_EVENT_INFO
			    (void *)mgmt_event_info(mgmt_event), mgmt_event->info_length,
#else
			    NULL, 0U,
#endif
			    it->user_data);
	}
}

static void mgmt_run_callbacks(const struct mgmt_event_entry * const mgmt_event)
{
	atomic_ptr_val_t prev;

	/* take the lock to prevent changes to the callback structure during use */
	(void)k_mutex_lock(&net_mgmt_callback_lock, K_FOREVER);

	/* Direct delivery can nest when a callback notifies another event */
	prev = atomic_ptr_set(&callback_thread, k_current_get());

	mgmt_run_static_callbacks(mgmt_event);
	mgmt_run_slist_callbacks(mgmt_event);

	(void)atomic_ptr_set(&callback_thread, prev);
	(void)k_mutex_unlock(&net_mgmt_callback_lock);

#ifdef CONFIG_NET_MGMT_EVENT_OWNED_INFO
	if (mgmt_event->owned_info != NULL) {
		memref_unref(mgmt_event->owned_info);
	}
#endif
}

bool net_mgmt_is_event_context(void)
{
	k_tid_t self = k_current_get();

	/* Read without the lock: only the current thread can set it to itself */
	if (atomic_ptr_get(&callback_thread) == self) {
		return true;
	}

#if defined(CONFIG_NET_MGMT_EVENT_QUEUE)
	/* Any work item on the queue that delivers events, also outside callbacks */
	if (k_work_queue_thread_get(mgmt_work_q_get()) == self) {
		return true;
	}
#endif

	return false;
}

static int mgmt_event_wait_call(struct net_if *iface,
				uint64_t mgmt_event_mask,
				uint64_t *raised_event,
				struct net_if **event_iface,
				const void **info,
				void *info_buf,
				size_t *info_length,
				k_timeout_t timeout)
{
	struct mgmt_event_wait sync_data = {
		.sync_call = Z_SEM_INITIALIZER(sync_data.sync_call, 0, 1),
#ifdef CONFIG_NET_MGMT_EVENT_INFO
		.info_buf = info_buf,
		.info_buf_len = info_buf != NULL ? *info_length : 0,
#endif /* CONFIG_NET_MGMT_EVENT_INFO */
	};
	struct net_mgmt_event_callback sync = {
		.sync_call = &sync_data.sync_call,
		.event_mask = mgmt_event_mask | NET_MGMT_SYNC_EVENT_BIT,
	};
	int ret;

	if (iface) {
		sync_data.iface = iface;
	}

	NET_DBG("Synchronous event 0x%" PRIx64 " wait %p", sync.event_mask, &sync);

	net_mgmt_add_event_callback(&sync);

	ret = k_sem_take(sync.sync_call, timeout);
	if (ret < 0) {
		if (ret == -EAGAIN) {
			ret = -ETIMEDOUT;
		}

		net_mgmt_del_event_callback(&sync);
		return ret;
	}

	if (raised_event) {
		*raised_event = sync.raised_event;
	}

	if (event_iface) {
		*event_iface = sync_data.iface;
	}

#ifdef CONFIG_NET_MGMT_EVENT_INFO
	if (info) {
		*info = sync.info;

		if (info_length) {
			*info_length = sync.info_length;
		}
	} else if (info_buf != NULL) {
		*info_length = sync.info_length;
	}
#else
	if (info_buf != NULL) {
		*info_length = 0;
	}
#endif /* CONFIG_NET_MGMT_EVENT_INFO */

	return ret;
}

void net_mgmt_add_event_callback(struct net_mgmt_event_callback *cb)
{
	NET_DBG("Adding event callback %p", cb);

	(void)k_mutex_lock(&net_mgmt_callback_lock, K_FOREVER);

	/* Remove the callback if it already exists to avoid loop */
	sys_slist_find_and_remove(&event_callbacks, &cb->node);

	sys_slist_prepend(&event_callbacks, &cb->node);

	mgmt_add_event_mask(cb->event_mask);

	(void)k_mutex_unlock(&net_mgmt_callback_lock);
}

void net_mgmt_del_event_callback(struct net_mgmt_event_callback *cb)
{
	NET_DBG("Deleting event callback %p", cb);

	(void)k_mutex_lock(&net_mgmt_callback_lock, K_FOREVER);

	sys_slist_find_and_remove(&event_callbacks, &cb->node);

	mgmt_rebuild_global_event_mask();

	(void)k_mutex_unlock(&net_mgmt_callback_lock);
}

static bool mgmt_notify_event(uint64_t mgmt_event, struct net_if *iface, const void *info,
			      size_t length, void *owned_info)
{
	if (mgmt_is_event_handled(mgmt_event)) {
		/* Readable layer code is starting from 1, thus the increment */
		NET_DBG("Notifying Event layer 0x%" PRIx64 " code 0x%" PRIx64 " type 0x%" PRIx64,
			NET_MGMT_GET_LAYER(mgmt_event) + 1,
			NET_MGMT_GET_LAYER_CODE(mgmt_event),
			NET_MGMT_GET_COMMAND(mgmt_event));

		return mgmt_push_event(mgmt_event, iface, info, length, owned_info);
	}

	return false;
}

void net_mgmt_event_notify_with_info(uint64_t mgmt_event, struct net_if *iface,
				     const void *info, size_t length)
{
	(void)mgmt_notify_event(mgmt_event, iface, info, length, NULL);
}

#ifdef CONFIG_NET_MGMT_EVENT_OWNED_INFO
void net_mgmt_event_notify_owned_info(uint64_t event, struct net_if *iface,
				      void *owned_info, size_t length)
{
	NET_ASSERT(owned_info != NULL);
	NET_ASSERT(length > 0U);

	if (!mgmt_notify_event(event, iface, NULL, length, owned_info)) {
		memref_unref(owned_info);
	}
}
#endif

int net_mgmt_event_wait(uint64_t mgmt_event_mask,
			uint64_t *raised_event,
			struct net_if **iface,
			const void **info,
			size_t *info_length,
			k_timeout_t timeout)
{
	return mgmt_event_wait_call(NULL, mgmt_event_mask,
				    raised_event, iface, info, NULL, info_length,
				    timeout);
}

int net_mgmt_event_wait_on_iface(struct net_if *iface,
				 uint64_t mgmt_event_mask,
				 uint64_t *raised_event,
				 const void **info,
				 size_t *info_length,
				 k_timeout_t timeout)
{
	NET_ASSERT(NET_MGMT_ON_IFACE(mgmt_event_mask));
	NET_ASSERT(iface);

	return mgmt_event_wait_call(iface, mgmt_event_mask,
				    raised_event, NULL, info, NULL, info_length,
				    timeout);
}

int net_mgmt_event_wait_copy(struct net_if *iface, uint64_t mgmt_event_mask,
			     uint64_t *raised_event, struct net_if **event_iface,
			     void *buf, size_t *length, k_timeout_t timeout)
{
	NET_ASSERT(iface == NULL || NET_MGMT_ON_IFACE(mgmt_event_mask));
	NET_ASSERT(buf != NULL);
	NET_ASSERT(length != NULL);

	return mgmt_event_wait_call(iface, mgmt_event_mask, raised_event, event_iface,
				    NULL, buf, length, timeout);
}

void net_mgmt_event_init(void)
{
	mgmt_rebuild_global_event_mask();

#if defined(CONFIG_NET_MGMT_EVENT_THREAD)
#if defined(CONFIG_NET_MGMT_THREAD_PRIO_CUSTOM)
#define THREAD_PRIORITY CONFIG_NET_MGMT_THREAD_PRIORITY
#elif defined(CONFIG_NET_TC_THREAD_COOPERATIVE)
/* Lowest priority cooperative thread */
#define THREAD_PRIORITY K_PRIO_COOP(CONFIG_NUM_COOP_PRIORITIES - 1)
#else
#define THREAD_PRIORITY K_PRIO_PREEMPT(CONFIG_NUM_PREEMPT_PRIORITIES - 1)
#endif
	struct k_work_queue_config q_cfg = {
		.name = "net_mgmt",
		.no_yield = false,
	};

	k_work_queue_init(&mgmt_work_q_obj);
	k_work_queue_start(&mgmt_work_q_obj, mgmt_stack,
			   K_KERNEL_STACK_SIZEOF(mgmt_stack),
			   THREAD_PRIORITY, &q_cfg);

	NET_DBG("Net MGMT initialized: queue of %u entries, stack size of %u",
		CONFIG_NET_MGMT_EVENT_QUEUE_SIZE,
		CONFIG_NET_MGMT_EVENT_STACK_SIZE);
#endif /* CONFIG_NET_MGMT_EVENT_THREAD */
}
