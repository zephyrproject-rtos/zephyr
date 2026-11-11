/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stddef.h>

#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/slist.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#include "buf_waiter.h"
#include "hci_core.h"

/* Submit the work item of a waiter. The caller holds wait_list->lock, so that the
 * work item is not submitted after bt_buf_waiter_cancel() has returned for the
 * waiter.
 */
static void waiter_resume(struct bt_buf_waiter *waiter)
{
	__maybe_unused int err;

	err = bt_work_submit(&waiter->work);
	__ASSERT(err >= 0, "Waiter %p not resumed (err %d)", waiter, err);
}

/* Resume the waiter that has waited longest, so that it tries the pool, where a
 * buffer may be left that no blocked thread has taken. The caller holds
 * wait_list->lock.
 */
static void first_waiter_resume(struct bt_buf_wait_list *wait_list)
{
	sys_snode_t *node = sys_slist_peek_head(&wait_list->list);

	if (node != NULL) {
		waiter_resume(CONTAINER_OF(node, struct bt_buf_waiter, node));
	}
}

/* Remove the waiter from the list of waiters. Returns the buffer that was given
 * to the waiter, or NULL if none was.
 */
static struct net_buf *waiter_leave(struct bt_buf_wait_list *wait_list,
				    struct bt_buf_waiter *waiter)
{
	k_spinlock_key_t key;
	struct net_buf *buf;

	key = k_spin_lock(&wait_list->lock);

	if (waiter->is_waiting) {
		const bool is_first = sys_slist_peek_head(&wait_list->list) == &waiter->node;

		(void)sys_slist_find_and_remove(&wait_list->list, &waiter->node);
		waiter->is_waiting = false;

		if (is_first) {
			first_waiter_resume(wait_list);
		}
	}

	buf = waiter->buf;
	waiter->buf = NULL;

	k_spin_unlock(&wait_list->lock, key);

	return buf;
}

void bt_buf_waiter_init(struct bt_buf_waiter *waiter, k_work_handler_t handler)
{
	waiter->buf = NULL;
	waiter->is_waiting = false;
	k_work_init(&waiter->work, handler);
}

struct net_buf *bt_buf_waiter_alloc(struct bt_buf_wait_list *wait_list,
				    struct bt_buf_waiter *waiter, struct net_buf_pool *pool)
{
	k_spinlock_key_t key;
	struct net_buf *buf;
	bool is_first;

	__ASSERT_NO_MSG(!k_is_in_isr());

	key = k_spin_lock(&wait_list->lock);

	buf = waiter->buf;
	waiter->buf = NULL;

	/* Add the waiter to the list before trying the pool. A buffer that is
	 * freed after a failed attempt then resumes the waiter.
	 */
	if (buf == NULL && !waiter->is_waiting) {
		sys_slist_append(&wait_list->list, &waiter->node);
		waiter->is_waiting = true;
	}

	is_first = sys_slist_peek_head(&wait_list->list) == &waiter->node;

	k_spin_unlock(&wait_list->lock, key);

	/* Only the waiter that has waited longest allocates from the pool */
	if (buf != NULL || !is_first) {
		return buf;
	}

	buf = net_buf_alloc(pool, K_NO_WAIT);
	if (buf != NULL) {
		struct net_buf *kept = waiter_leave(wait_list, waiter);

		/* Free a buffer that was given to the waiter while it allocated
		 * this one from the pool
		 */
		net_buf_drop(&kept);
	}

	return buf;
}

void bt_buf_wait_list_buf_destroy(struct bt_buf_wait_list *wait_list, struct net_buf *buf)
{
	struct bt_buf_waiter *waiter = NULL;
	k_spinlock_key_t key;

	key = k_spin_lock(&wait_list->lock);

	/* Give the freed buffers alternately to the first waiter and to the
	 * pool, where a thread blocked in net_buf_alloc() gets a buffer first,
	 * so that the waiters and the blocked threads cannot starve each other
	 */
	if (!wait_list->is_last_kept) {
		sys_snode_t *node = sys_slist_get(&wait_list->list);

		if (node != NULL) {
			waiter = CONTAINER_OF(node, struct bt_buf_waiter, node);
			waiter->is_waiting = false;
			waiter->buf = net_buf_reuse(&buf);
			waiter_resume(waiter);
		}
	}

	wait_list->is_last_kept = waiter != NULL;

	/* The lock is not held for net_buf_destroy(): it can make a thread that
	 * is blocked in net_buf_alloc() ready, and the kernel does not switch
	 * to that thread while a spinlock is held
	 */
	k_spin_unlock(&wait_list->lock, key);

	if (waiter == NULL) {
		net_buf_destroy(buf);
	}

	/* Resume the waiter that is now first. If the buffer went to the pool,
	 * the waiter can take it if no blocked thread has taken it. If the
	 * buffer went to the previous first waiter, the pool can still hold a
	 * buffer that the new first waiter can take.
	 */
	key = k_spin_lock(&wait_list->lock);
	first_waiter_resume(wait_list);
	k_spin_unlock(&wait_list->lock, key);
}

void bt_buf_waiter_cancel(struct bt_buf_wait_list *wait_list, struct bt_buf_waiter *waiter)
{
	struct net_buf *kept = waiter_leave(wait_list, waiter);

	net_buf_drop(&kept);
}
