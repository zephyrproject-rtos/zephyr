/*
 * Copyright (c) 2026 Picoheart Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/util.h>

#if defined(CONFIG_SHELL_SCRIPT_BACKEND_UART)
#include <zephyr/shell/shell_uart.h>
#elif defined(CONFIG_SHELL_SCRIPT_BACKEND_RTT)
#include <zephyr/shell/shell_rtt.h>
#elif defined(CONFIG_SHELL_SCRIPT_BACKEND_DUMMY)
#include <zephyr/shell/shell_dummy.h>
#elif defined(CONFIG_SHELL_SCRIPT_BACKEND_TELNET)
#include <zephyr/shell/shell_telnet.h>
#elif defined(CONFIG_SHELL_SCRIPT_BACKEND_RPMSG)
#include <zephyr/shell/shell_rpmsg.h>
#elif defined(CONFIG_SHELL_SCRIPT_BACKEND_MQTT)
#include <zephyr/shell/shell_mqtt.h>
#elif defined(CONFIG_SHELL_SCRIPT_BACKEND_ADSP_MEMORY_WINDOW)
#include <zephyr/shell/shell_adsp_memory_window.h>
#endif

extern const char z_shell_script_content[];

#define SCRIPT_READY_POLL_MS 10

#define SCRIPT_THREAD_PRIORITY								\
	COND_CODE_1(CONFIG_SHELL_SCRIPT_THREAD_PRIORITY_OVERRIDE,		\
		    (CONFIG_SHELL_SCRIPT_THREAD_PRIORITY),			\
		    (K_LOWEST_APPLICATION_THREAD_PRIO))

BUILD_ASSERT(SCRIPT_THREAD_PRIORITY >= K_HIGHEST_APPLICATION_THREAD_PRIO &&
	     SCRIPT_THREAD_PRIORITY <= K_LOWEST_APPLICATION_THREAD_PRIO,
	     "Invalid priority for the shell script thread");

static const struct shell *script_shell_get(void)
{
#if defined(CONFIG_SHELL_SCRIPT_BACKEND_UART)
	return shell_backend_uart_get_ptr();
#elif defined(CONFIG_SHELL_SCRIPT_BACKEND_RTT)
	return shell_backend_rtt_get_ptr();
#elif defined(CONFIG_SHELL_SCRIPT_BACKEND_DUMMY)
	return shell_backend_dummy_get_ptr();
#elif defined(CONFIG_SHELL_SCRIPT_BACKEND_TELNET)
	return shell_backend_telnet_get_ptr();
#elif defined(CONFIG_SHELL_SCRIPT_BACKEND_RPMSG)
	return shell_backend_rpmsg_get_ptr();
#elif defined(CONFIG_SHELL_SCRIPT_BACKEND_MQTT)
	return shell_backend_mqtt_get_ptr();
#elif defined(CONFIG_SHELL_SCRIPT_BACKEND_ADSP_MEMORY_WINDOW)
	return shell_backend_adsp_memory_window_get_ptr();
#else
	return NULL;
#endif
}

static void script_thread(void *p1, void *p2, void *p3)
{
	const struct shell *sh;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	sh = script_shell_get();
	if (sh == NULL) {
		return;
	}

	/* Wait until the selected backend has been started. */
	while (!shell_ready(sh)) {
		k_sleep(K_MSEC(SCRIPT_READY_POLL_MS));
	}

	/* The shell thread executes the script through its input state machine,
	 * so no shell state is accessed from this thread. Retry if the shell
	 * stopped between the readiness check and the injection; other errors
	 * cannot happen here (thread context, no command nesting, and line
	 * lengths are validated at build time).
	 */
	while (shell_inject_cmd(sh, z_shell_script_content) == -EAGAIN) {
		k_sleep(K_MSEC(SCRIPT_READY_POLL_MS));
	}
}

K_THREAD_DEFINE(shell_script_thread, CONFIG_SHELL_SCRIPT_STACK_SIZE,
		script_thread, NULL, NULL, NULL,
		SCRIPT_THREAD_PRIORITY, 0,
		CONFIG_SHELL_SCRIPT_DELAY_MS);
