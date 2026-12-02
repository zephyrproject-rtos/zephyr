/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Queue element for pipeline-level threading.
 * @ingroup mpipe_queue
 *
 * The queue element splits a pipeline into two segments running on two threads:
 * upstream deposits buffers into the queue, and a dedicated thread pulls them
 * and pushes them to the rest of the pipeline.
 */

#ifndef ZEPHYR_INCLUDE_MPIPE_BASE_MPIPE_QUEUE_H_
#define ZEPHYR_INCLUDE_MPIPE_BASE_MPIPE_QUEUE_H_

/**
 * @defgroup mpipe_queue Queues
 * @ingroup mpipe_base
 * @brief Pipeline-level threading element.
 * @{
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#include <zephyr/mpipe/mpipe_element.h>
#include <zephyr/mpipe/mpipe_thread.h>
#include <zephyr/mpipe/mpipe_transform.h>

/**
 * @brief Queue property identifiers
 */
enum {
	/** Number of buffers the queue can hold (uint8_t, by value) */
	MPIPE_PROP_BASE_QUEUE_SIZE = MPIPE_PROP_TRANSFORM_LAST,
	/** Scheduling priority of the queue's thread (int, by value) */
	MPIPE_PROP_BASE_QUEUE_THREAD_PRIORITY,
	/** What a full queue does with a new buffer, an @ref mpipe_base_queue_leak by value */
	MPIPE_PROP_BASE_QUEUE_LEAK,
};

/**
 * @brief What a full queue does with a new buffer
 *
 * A queue is first a thread boundary that loses nothing, so by default a
 * full queue holds the producer until the consumer frees a slot. A live
 * source feeding a slower branch would rather drop: a leak policy bounds
 * the latency instead of the producer. End of stream is never dropped.
 */
enum mpipe_base_queue_leak {
	/** Block the producer until a slot is free */
	MPIPE_BASE_QUEUE_LEAK_NONE = 0,
	/** Drop the oldest queued buffer: the consumer always gets the freshest */
	MPIPE_BASE_QUEUE_LEAK_OLDEST,
	/** Drop the arriving buffer: the queued ones are delivered in order */
	MPIPE_BASE_QUEUE_LEAK_NEWEST,
};

/**
 * @brief Queue element structure
 */
struct mpipe_queue {
	/** Base transform element */
	struct mpipe_transform transform;
	/** Dedicated thread for downstream processing */
	struct mpipe_thread thread;
	/**
	 * Queue of buffer pointers. A k_msgq rather than a k_fifo, so that one
	 * buffer can wait in several queues at once behind a tee.
	 */
	struct k_msgq msgq;
	/**
	 * Backing storage for the message queue, sized for the largest queue
	 * plus the EOS and pause sentinels
	 */
	char msgq_buffer[(CONFIG_MPIPE_BASE_QUEUE_MAX_SIZE + 2) * sizeof(void *)];
	/**
	 * Buffers the queue can still take when it never drops one. The producer
	 * waits on it, so that the two spare slots of the message queue stay free
	 * for the sentinels.
	 */
	struct k_sem free_slots;
	/**
	 * Number of buffers the queue can hold, bounded by
	 * @kconfig{CONFIG_MPIPE_BASE_QUEUE_MAX_SIZE} and applied on READY -> PAUSED
	 */
	uint8_t size;
	/** Leak policy of a full queue, an @ref mpipe_base_queue_leak */
	uint8_t leak;
	/** Pool the element downstream proposed, or NULL (not owned) */
	struct mpipe_buffer_pool *downstream_pool;
	/** Config the element downstream proposed, by value or from its pool */
	struct mpipe_buffer_pool_config downstream_cfg;
	/**
	 * Set when the queue is flushed or stopped: the processing function drops
	 * buffers instead of enqueuing them, and a producer waiting for a slot is
	 * released.
	 */
	atomic_t flushing;
};

/**
 * @brief Initialize a queue element
 *
 * @param queue Pointer to the element to initialize.
 * @param id Unique element identifier.
 *
 * @return 0 on success, negative errno otherwise.
 */
int mpipe_queue_init(struct mpipe_queue *queue, uint8_t id);

/** @} */

#endif /* ZEPHYR_INCLUDE_MPIPE_BASE_MPIPE_QUEUE_H_ */
