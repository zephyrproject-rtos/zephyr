/*
 * Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_PROFILING_PERF_EVENT_INTERNAL_H_
#define ZEPHYR_SUBSYS_PROFILING_PERF_EVENT_INTERNAL_H_

#include <zephyr/profiling/perf_provider.h>

/** Callback used to report a registered performance event provider. */
typedef int (*z_perf_provider_list_cb_t)(const struct perf_event_provider *provider,
					 void *user_data);

int z_perf_provider_list(z_perf_provider_list_cb_t callback, void *user_data);
int z_perf_provider_event_list(const char *provider_name, perf_event_list_cb_t callback,
			       void *user_data);

#endif /* ZEPHYR_SUBSYS_PROFILING_PERF_EVENT_INTERNAL_H_ */
