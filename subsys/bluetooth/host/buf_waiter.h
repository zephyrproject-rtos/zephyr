/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_BLUETOOTH_HOST_BUF_WAITER_H_
#define ZEPHYR_SUBSYS_BLUETOOTH_HOST_BUF_WAITER_H_

#include <stdbool.h>

#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/slist.h>

/*
 * Buffer allocation for code that must not block in net_buf_alloc()
 *
 * Code on the Bluetooth workqueue (bt_workq) that sends a PDU in response to
 * a received one must not wait for a buffer: while bt_workq waits, it does
 * not process received data, and that processing can be what frees the
 * buffer. Allocating with K_NO_WAIT and trying again later is not enough
 * either, because the kernel gives a freed buffer to a thread blocked in
 * net_buf_alloc() before the pool gets it.
 *
 * Such code allocates through a waiter instead. When the pool is empty, the
 * waiter is added to the pool's list of waiters. The destroy callback of the
 * pool frees its buffers with bt_buf_wait_list_buf_destroy(), which gives the
 * freed buffers alternately to the waiter that has waited longest and to the
 * pool, so that the waiters and the blocked threads cannot starve each other.
 *
 * After each freed buffer, the work handler of a waiter runs on bt_workq to
 * allocate again. If the buffer went to the pool, a blocked thread can have
 * taken it by then. The allocation fails again in that case, the waiter keeps
 * its place in the list, and the handler runs again after the next buffer is
 * freed.
 */

/**
 * @brief List of the waiters of one net_buf pool
 *
 * Define it with BT_BUF_WAIT_LIST_DEFINE(). The members are used only by the
 * functions in this header.
 */
struct bt_buf_wait_list {
	struct k_spinlock lock;
	/* Waiters without a buffer, in the order in which they started to wait */
	sys_slist_t list;
	/* The buffer freed last was given to a waiter */
	bool is_last_kept;
};

#define BT_BUF_WAIT_LIST_DEFINE(_name)                                                             \
	struct bt_buf_wait_list _name = {                                                          \
		.list = SYS_SLIST_STATIC_INIT(&(_name).list),                                      \
	}

/**
 * @brief A user of a net_buf pool that cannot wait for a buffer
 *
 * Initialize it with bt_buf_waiter_init(). The handler finds the waiter from
 * its work item with CONTAINER_OF(work, struct bt_buf_waiter, work). The
 * other members are used only by the functions in this header.
 */
struct bt_buf_waiter {
	sys_snode_t node;
	/* Buffer that bt_buf_wait_list_buf_destroy() has given to the waiter */
	struct net_buf *buf;
	struct k_work work;
	/* The waiter is in the list of its pool's waiters */
	bool is_waiting;
};

/**
 * @brief Initialize a waiter.
 *
 * @param waiter The waiter.
 * @param handler Work handler that runs on bt_workq after a buffer has been
 *                freed. The handler calls bt_buf_waiter_alloc() again, which can
 *                return NULL again.
 */
void bt_buf_waiter_init(struct bt_buf_waiter *waiter, k_work_handler_t handler);

/**
 * @brief Allocate a buffer for a waiter without blocking.
 *
 * If no buffer is available, the waiter is added to the list of waiters, and
 * its handler runs on bt_workq after a buffer has been freed.
 *
 * The caller must not call this function and bt_buf_waiter_cancel() for the
 * same waiter at the same time, for example by calling both only from one
 * thread or only while holding one lock. Otherwise the waiter can wait again,
 * or the caller can get a buffer, after bt_buf_waiter_cancel() has returned.
 *
 * Never call this function from an interrupt: an interrupt can run in the
 * middle of a call for the same waiter in a thread.
 *
 * @param wait_list List of the waiters of @p pool.
 * @param waiter The waiter.
 * @param pool Pool to allocate the buffer from.
 *
 * @return A buffer, as from net_buf_alloc(), or NULL if none is available.
 */
struct net_buf *bt_buf_waiter_alloc(struct bt_buf_wait_list *wait_list,
				    struct bt_buf_waiter *waiter, struct net_buf_pool *pool);

/**
 * @brief Free a buffer of a pool that has waiters.
 *
 * A pool that is used with bt_buf_waiter_alloc() frees its buffers with this
 * function instead of net_buf_destroy(), in the destroy callback of the pool
 * or in code that the callback defers the freeing to. The buffer goes either
 * to the waiter that has waited longest or back to the pool. It can be called
 * in any context in which a buffer can be unreferenced.
 *
 * @param wait_list List of the waiters of the buffer's pool.
 * @param buf The buffer.
 */
void bt_buf_wait_list_buf_destroy(struct bt_buf_wait_list *wait_list, struct net_buf *buf);

/**
 * @brief Stop a waiter from waiting for a buffer.
 *
 * The waiter is removed from the list of waiters, and a buffer that was given
 * to it is freed. The work item of the waiter may already be submitted, so its
 * handler can still run once after this function returns.
 *
 * A waiter in memory that is never freed needs nothing more, if its handler
 * finds out that there is nothing left to send. Before the memory of a waiter
 * is freed or reused, the caller must also cancel the work item. This function
 * does not do that, because it cannot wait for the handler: it is called on
 * bt_workq, which runs the handler, and waiting there would never end if the
 * caller is the handler itself. On bt_workq the caller uses k_work_cancel(),
 * and on any other thread k_work_cancel_sync().
 *
 * @param wait_list List of the waiters of the pool.
 * @param waiter The waiter.
 */
void bt_buf_waiter_cancel(struct bt_buf_wait_list *wait_list, struct bt_buf_waiter *waiter);

#endif /* ZEPHYR_SUBSYS_BLUETOOTH_HOST_BUF_WAITER_H_ */
