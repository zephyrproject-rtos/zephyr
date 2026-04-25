/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <threads.h>

#include <zephyr/sys/thread.h>
#include <zephyr/toolchain.h>

void call_once(once_flag *flag, void (*func)(void))
{
	sys_thread_once(flag, func);
}
