/*
 * Copyright (c) 2026 Måns Ansgariusson <mansgariusson@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */
/**
 * @file
 * @brief Shared engine for the queue-centric work queue variants
 * @ingroup workq_common_apis
 */

#ifndef ZEPHYR_INCLUDE_WORKQS_ENGINE_H_
#define ZEPHYR_INCLUDE_WORKQS_ENGINE_H_
#include <zephyr/kernel.h>
#include <zephyr/sys/sflist.h>

/**
 * @defgroup workq_apis Work queue (workq)
 * @ingroup kernel_apis
 * @brief Queue-centric work queue with multi-threaded execution
 *
 * A work queue defers work from interrupt context or from a high-priority
 * thread to one or more dedicated worker threads. Each variant (for example
 * @ref workq_fifo_apis) supplies the policy that
 * determines the order in which ready work is executed.
 */

/**
 * @defgroup workq_common_apis Common work queue types
 * @ingroup workq_apis
 * @brief Types shared by every work queue variant
 *
 * These types are used by all work queue variants: the handler signature and
 * the work item header embedded in every work item, together with the worker
 * thread object and its configuration.
 * @{
 */

struct work_base;

/**
 * @brief Signature for a work item handler function.
 *
 * @param work Work item being executed.
 */
typedef void (*work_fn_t)(struct work_base *work);

/**
 * @cond INTERNAL_HIDDEN
 */

/** @brief Work queue state flags. */
enum workq_flags {
	/** Queue accepts new submissions. */
	WORKQ_FLAG_OPEN = BIT(0),
	/** Scheduling of delayed items is suspended. */
	WORKQ_FLAG_FROZEN = BIT(1),
};

/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @brief Base work item shared by all work queue variants.
 *
 * A variant embeds this and recovers its concrete type with @ref CONTAINER_OF.
 * All items submitted to one queue must be of the same variant type. All the
 * members are internal and should not be accessed directly.
 */
struct work_base {
/**
 * @cond INTERNAL_HIDDEN
 */
	work_fn_t fn;
	sys_sfnode_t node;
	k_timepoint_t exec_time;
/**
 * INTERNAL_HIDDEN @endcond
 */
};

/**
 * @cond INTERNAL_HIDDEN
 */

/**
 * @brief Shared engine backing every work queue variant.
 *
 * A variant embeds this as a member named @c engine. All the members are
 * internal and should not be accessed directly.
 */
struct workq_engine {
	struct _timeout timeout;
	sys_sflist_t pending;
	sys_sflist_t delayed;
	_wait_q_t idle;
	_wait_q_t drain;
	void (*enqueue)(struct workq_engine *wq, struct work_base *work);
	struct k_spinlock lock;
	uint16_t flags;
	uint16_t running;
};

/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @cond INTERNAL_HIDDEN
 *
 * The following declarations form the private engine contract shared by the
 * work queue variants. Applications use the typed variant wrappers instead.
 */

void z_work_init(struct work_base *work, work_fn_t fn);

void z_workq_engine_init(struct workq_engine *wq,
			 void (*enqueue)(struct workq_engine *wq, struct work_base *work));

void z_workq_open(struct workq_engine *wq);
void z_workq_close(struct workq_engine *wq);
void z_workq_freeze(struct workq_engine *wq);
void z_workq_thaw(struct workq_engine *wq);

int z_workq_run(struct workq_engine *wq, k_timeout_t timeout, const bool *stop);
void z_workq_stop_runner(struct workq_engine *wq, bool *stop);
int z_workq_drain(struct workq_engine *wq, k_timeout_t timeout);

int z_workq_cancel(struct workq_engine *wq, struct work_base *work);
struct work_base *z_workq_pop(struct workq_engine *wq);

/**
 * @brief Statically initialize a work queue engine in the open state.
 *
 * @param obj Name of the variant object embedding the engine.
 * @param enqueue_fn Ordering policy used to enqueue ready work.
 */
#define WORKQ_ENGINE_INITIALIZER(obj, enqueue_fn)			\
{									\
	.flags = WORKQ_FLAG_OPEN,					\
	.lock = (struct k_spinlock){},					\
	.idle = Z_WAIT_Q_INIT(&(obj).engine.idle),			\
	.drain = Z_WAIT_Q_INIT(&(obj).engine.drain),			\
	.pending = SYS_SFLIST_STATIC_INIT(&(obj).engine.pending),	\
	.delayed = SYS_SFLIST_STATIC_INIT(&(obj).engine.delayed),	\
	.enqueue = (enqueue_fn),					\
}

/**
 * INTERNAL_HIDDEN @endcond
 */

/** @} */

#endif /* ZEPHYR_INCLUDE_WORKQS_ENGINE_H_ */
