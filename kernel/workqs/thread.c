/*
 * Copyright (c) 2026 Måns Ansgariusson <mansgariusson@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/workqs/thread.h>

static const struct workq_thread_config default_cfg = {
	.prio = K_LOWEST_APPLICATION_THREAD_PRIO,
};

void z_workq_thread_fn(void *arg1, void *arg2, void *arg3)
{
	struct workq_thread *wqt = (struct workq_thread *)arg1;

	while (z_workq_run(wqt->wq, K_FOREVER, &wqt->stop) == 0) {
	}
}

void z_workq_thread_init(struct workq_thread *wt, struct workq_engine *wq, k_thread_stack_t *stack,
		size_t stack_size, const struct workq_thread_config *cfg)
{
	wt->wq = wq;
	wt->running = false;
	wt->stop = false;

	wt->stack = stack;
	wt->stack_size = stack_size;
	wt->cfg = cfg ? cfg : &default_cfg;
}

int z_workq_thread_start(struct workq_thread *wqt)
{
	if (wqt->running) {
		return -EALREADY;
	}

	wqt->running = true;
	wqt->stop = false;
	(void)k_thread_create(&wqt->thread, wqt->stack, wqt->stack_size,
			z_workq_thread_fn, wqt, NULL, NULL,
			wqt->cfg->prio, 0, K_NO_WAIT);
	if (wqt->cfg->name) {
		(void)k_thread_name_set(&wqt->thread, wqt->cfg->name);
	}

	return 0;
}

int z_workq_thread_stop(struct workq_thread *wqt, k_timeout_t timeout)
{
	int rc;

	if (!wqt->running) {
		return 0;
	}

	z_workq_stop_runner(wqt->wq, &wqt->stop);
	rc = k_thread_join(&wqt->thread, timeout);
	wqt->running = rc != 0;

	return rc;
}
