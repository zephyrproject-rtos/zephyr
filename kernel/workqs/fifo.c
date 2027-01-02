/*
 * Copyright (c) 2026 Måns Ansgariusson <mansgariusson@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/workqs/fifo.h>
#include <ksched.h>
#include "internal.h"

void workq_fifo_enqueue(struct workq_engine *wq, struct work_base *work)
{
	sys_sflist_append(&wq->pending, &work->node);
}

int workq_fifo_delayed_submit(struct workq_fifo *wq, struct workq_fifo_work *work,
			      k_timeout_t delay)
{
	int rc;
	k_spinlock_key_t key = k_spin_lock(&wq->engine.lock);

	rc = z_workq_submit_guard(&wq->engine, &work->base);
	if (rc == 0) {
		z_workq_schedule(&wq->engine, &work->base, delay);
	}
	z_reschedule(&wq->engine.lock, key);

	return rc;
}

int workq_fifo_reschedule(struct workq_fifo *wq, struct workq_fifo_work *work, k_timeout_t delay)
{
	int rc;
	k_spinlock_key_t key = k_spin_lock(&wq->engine.lock);

	rc = z_workq_reschedule_guard(&wq->engine, &work->base);
	if (rc == 0) {
		z_workq_schedule(&wq->engine, &work->base, delay);
	}
	z_reschedule(&wq->engine.lock, key);

	return rc;
}
