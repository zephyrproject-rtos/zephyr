/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright 2026 Mohammed El Amrani
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>

#include "test_modules.h"

LOG_MODULE_REGISTER(log_gc_a_used, LOG_LEVEL_INF);

void log_gc_a_used_module_run(void)
{
	LOG_INF("Used logging module A");
}

#if defined(CONFIG_LOG_RUNTIME_FILTERING)
const volatile struct log_source_anchor *log_gc_a_used_anchor(void)
{
	return __log_current_data;
}
#endif
