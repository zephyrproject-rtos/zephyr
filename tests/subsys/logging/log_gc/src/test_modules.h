/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright 2026 Mohammed El Amrani
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TESTS_SUBSYS_LOGGING_LOG_GC_TEST_MODULES_H_
#define TESTS_SUBSYS_LOGGING_LOG_GC_TEST_MODULES_H_

#include <zephyr/logging/log_instance.h>

void log_gc_a_used_module_run(void);
void log_gc_used_module_run(void);

#if defined(CONFIG_LOG_RUNTIME_FILTERING)
const volatile struct log_source_anchor *log_gc_a_used_anchor(void);
const volatile struct log_source_anchor *log_gc_used_anchor(void);
#endif

#endif /* TESTS_SUBSYS_LOGGING_LOG_GC_TEST_MODULES_H_ */
