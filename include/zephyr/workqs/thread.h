/*
 * Copyright (c) 2026 Måns Ansgariusson <mansgariusson@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ZEPHYR_INCLUDE_WORKQS_THREAD_H_
#define ZEPHYR_INCLUDE_WORKQS_THREAD_H_
#include <zephyr/workqs/engine.h>

/**
 * @addtogroup workq_common_apis
 * @{
 */

/** @brief Configuration for a work queue thread. */
struct workq_thread_config {
	/** Thread name, or NULL for an unnamed thread. */
	const char *name;
	/** Thread scheduling priority. */
	int prio;
};

/**
 * @brief A thread that services a work queue.
 *
 * All the members are internal and should not be accessed directly.
 */
struct workq_thread {
/**
 * @cond INTERNAL_HIDDEN
 */
	struct workq_engine *wq;
	bool running;
	bool stop;

	const struct workq_thread_config *cfg;
	struct k_thread thread;
	k_thread_stack_t *stack;
	size_t stack_size;
/**
 * INTERNAL_HIDDEN @endcond
 */
};

/**
 * @cond INTERNAL_HIDDEN
 */

void z_workq_thread_init(struct workq_thread *wt, struct workq_engine *wq, k_thread_stack_t *stack,
			 size_t stack_size, const struct workq_thread_config *cfg);
int z_workq_thread_start(struct workq_thread *wt);
int z_workq_thread_stop(struct workq_thread *wt, k_timeout_t timeout);
void z_workq_thread_fn(void *arg1, void *arg2, void *arg3);

#define Z_WORKQ_THREAD_CONFIG(cfg_name, thread_name, priority)	\
	static const struct workq_thread_config cfg_name = {	\
		.name = #thread_name,				\
		.prio = priority,				\
	}

#define Z_WORKQ_THREAD_DEFINE(name, engine_ptr, stack_sz, priority)				\
	K_THREAD_STACK_DEFINE(stack_##name, stack_sz);						\
	Z_WORKQ_THREAD_CONFIG(cfg_##name, name, priority);					\
	static struct workq_thread name = {							\
		.running = true,								\
		.wq = (engine_ptr),								\
		.stack = stack_##name,								\
		.stack_size = stack_sz,								\
		.cfg = &cfg_##name,								\
	};											\
	STRUCT_SECTION_ITERABLE(_static_thread_data, _k_thread_data_##name) =			\
		Z_THREAD_INITIALIZER(&(name).thread,						\
				     stack_##name, stack_sz,					\
				     z_workq_thread_fn, &(name), NULL, NULL, priority, 0, 0, name)

#define Z_WORKQ_THREAD_INITIALIZE(obj, engine_ptr, cfg_name, sstack, sstack_size)	\
	{										\
		.wq = (engine_ptr),							\
		.stack = sstack,							\
		.stack_size = sstack_size,						\
		.cfg = cfg_name,							\
	}

/**
 * INTERNAL_HIDDEN @endcond
 */

/**
 * @brief Statically define a work queue thread configuration
 *
 * @param cfg_name name of the work queue thread configuration variable
 * @param thread_name name of the work queue thread
 * @param priority thread priority
 */
#define WORKQ_THREAD_CONFIG(cfg_name, thread_name, priority)	\
	Z_WORKQ_THREAD_CONFIG(cfg_name, thread_name, priority)

/**
 * @brief Statically initialize a work queue thread configuration
 *
 * @param thread_name name of the work queue thread
 * @param priority thread priority
 */
#define WORKQ_THREAD_CONFIG_INITIALIZER(thread_name, priority)	\
	{							\
		.name = #thread_name,				\
		.prio = priority,				\
	}

/** @} */

#endif /* ZEPHYR_INCLUDE_WORKQS_THREAD_H_ */
