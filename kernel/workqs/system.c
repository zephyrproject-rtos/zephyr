/*
 * Copyright (c) 2026 Måns Ansgariusson <mansgariusson@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/workqs/fifo.h>
#include <kernel_internal.h>
#include <kthread.h>

static K_KERNEL_STACK_DEFINE(sys_workq_fifo_stack, CONFIG_SYSTEM_WORKQ_FIFO_STACK_SIZE);
static struct workq_thread sys_workq_fifo_thread;

WORKQ_FIFO_DEFINE(sys_workq_fifo);

static void sys_workq_fifo_init(void)
{
	static const struct workq_thread_config cfg = {
		.name = "sysworkq_fifo",
		.prio = CONFIG_SYSTEM_WORKQ_FIFO_PRIORITY,
	};

	workq_fifo_thread_init(&sys_workq_fifo_thread, &sys_workq_fifo, sys_workq_fifo_stack,
			       K_KERNEL_STACK_SIZEOF(sys_workq_fifo_stack), &cfg);
	(void)workq_fifo_thread_start(&sys_workq_fifo_thread);
	z_thread_essential_set(&sys_workq_fifo_thread.thread);
}

K_KERNEL_INIT_POST(sys_workq_fifo_init);
