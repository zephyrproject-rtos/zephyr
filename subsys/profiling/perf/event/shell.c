/*
 * Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "internal.h"

#include <errno.h>
#include <inttypes.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/profiling/perf.h>
#include <zephyr/profiling/perf_provider.h>
#include <zephyr/shell/shell.h>

struct perf_shell_list_context {
	const struct shell *sh;
	const char *provider_name;
};

static K_MUTEX_DEFINE(perf_stat_lock);
static struct perf_event_handle events[CONFIG_PROFILING_PERF_EVENTS_MAX_EVENTS];
static char names[CONFIG_PROFILING_PERF_EVENTS_MAX_EVENTS][CONFIG_PROFILING_PERF_EVENTS_NAME_MAX];
static struct perf_stat_config current_config = {
	.events = events,
};

static void perf_shell_result_print_locked(const struct shell *sh)
{
	shell_print(sh, "Perf buffer type: stat, version: 1");
	for (size_t i = 0U; i < current_config.num_events; i++) {
		const struct perf_event_handle *event = &events[i];

		if (event->status == 0) {
			shell_print(sh, "%20" PRIu64 "  %s", event->final_count - event->baseline,
				    names[i]);
		} else {
			shell_print(sh, "%20s  %s (%d)", "error", names[i],
				    event->status);
		}
	}
}

static int perf_shell_list_event(const char *event_name, const char *description, void *user_data)
{
	struct perf_shell_list_context *context = user_data;

	if (event_name == NULL) {
		return -EINVAL;
	}

	shell_print(context->sh, "%s.%s : %s", context->provider_name, event_name,
		    description == NULL ? "-" : description);
	return 0;
}

static int perf_shell_list_provider(const struct perf_event_provider *provider, void *user_data)
{
	const struct perf_shell_list_context *context = user_data;

	shell_print(context->sh, "%s : %s", provider->name,
		    provider->description == NULL ? "-" : provider->description);
	return 0;
}

static const char *perf_shell_error_reason(int error)
{
	switch (error) {
	case -ENODEV:
		return "provider unavailable";
	case -ENOTSUP:
		return "operation not supported";
	default:
		return "provider error";
	}
}

static int cmd_perf_list(const struct shell *sh, size_t argc, char **argv)
{
	struct perf_shell_list_context context = {.sh = sh};
	int ret;

	if (argc == 1U) {
		ret = z_perf_provider_list(perf_shell_list_provider, &context);
		if (ret != 0) {
			shell_error(sh, "Failed to list providers: %s (%d)",
				    perf_shell_error_reason(ret), ret);
		}
		return ret;
	}

	context.provider_name = argv[1];

	ret = z_perf_provider_event_list(argv[1], perf_shell_list_event, &context);
	if (ret != 0) {
		if (ret == -ENOENT) {
			shell_error(sh, "Provider not found: %s", argv[1]);
		} else {
			shell_error(sh, "Failed to list events for %s: %s (%d)", argv[1],
				    perf_shell_error_reason(ret), ret);
		}
	}

	return ret;
}

static int cmd_perf_stat_start(const struct shell *sh, size_t argc, char **argv)
{
	size_t event_count;
	int ret;

	k_mutex_lock(&perf_stat_lock, K_FOREVER);
	if (argc < 3U || ((argc - 1U) % 2U) != 0U) {
		ret = -EINVAL;
		goto out;
	}
	event_count = (argc - 1U) / 2U;
	if (event_count > ARRAY_SIZE(events)) {
		ret = -ENOSPC;
		goto out;
	}

	if (current_config.num_events > 0U) {
		shell_warn(sh, "Perf stat is running");
		ret = -EBUSY;
		goto out;
	}

	for (size_t i = 0U; i < event_count; i++) {
		const char *option = argv[1U + (2U * i)];
		const char *name = argv[2U + (2U * i)];
		size_t name_len;

		if (strcmp(option, "-e") != 0) {
			ret = -EINVAL;
			goto out;
		}
		name_len = strlen(name);
		if (name_len >= sizeof(names[i])) {
			ret = -ENAMETOOLONG;
			goto out;
		}

		ret = perf_event_lookup(name, &events[i]);
		if (ret != 0) {
			if (ret == -ENOENT) {
				shell_error(sh, "Event not found: %s", name);
			} else {
				shell_error(sh, "Failed to look up %s: %s (%d)", name,
					    perf_shell_error_reason(ret), ret);
			}
			goto out;
		}
		memcpy(names[i], name, name_len + 1U);
	}

	current_config.num_events = event_count;
	ret = perf_stat_start(&current_config);
	if (ret == 0) {
		shell_print(sh, "Perf stat started");
	} else {
		current_config.num_events = 0U;
		if (ret == -EBUSY) {
			shell_warn(sh, "Perf stat is running");
		} else {
			shell_error(sh, "Failed to start perf stat (%d)", ret);
		}
	}

out:
	k_mutex_unlock(&perf_stat_lock);
	return ret;
}

static int cmd_perf_stat_stop(const struct shell *sh, size_t argc, char **argv)
{
	int ret;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	k_mutex_lock(&perf_stat_lock, K_FOREVER);
	if (current_config.num_events == 0U) {
		ret = -EINVAL;
		goto out;
	}

	ret = perf_stat_stop(&current_config);
	if (ret != 0) {
		goto out;
	}

	perf_shell_result_print_locked(sh);
	current_config.num_events = 0U;

out:
	k_mutex_unlock(&perf_stat_lock);
	return ret;
}

static int cmd_perf_stat_info(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	k_mutex_lock(&perf_stat_lock, K_FOREVER);
	if (current_config.num_events == 0U) {
		shell_print(sh, "Perf stat is idle");
	} else {
		shell_print(sh, "Perf stat is running");
		shell_print(sh, "Events: %zu", current_config.num_events);
		for (size_t i = 0U; i < current_config.num_events; i++) {
			shell_print(sh, "  %s", names[i]);
		}
	}
	k_mutex_unlock(&perf_stat_lock);
	return 0;
}

/* perf stat start uses three command words and two arguments per event. */
BUILD_ASSERT(
	CONFIG_SHELL_ARGC_MAX >= 3 + 2 * CONFIG_PROFILING_PERF_EVENTS_MAX_EVENTS,
	"CONFIG_SHELL_ARGC_MAX must be at least 3 + 2 * CONFIG_PROFILING_PERF_EVENTS_MAX_EVENTS");

#define PERF_STAT_START_OPTIONAL_ARGS (2 * (CONFIG_PROFILING_PERF_EVENTS_MAX_EVENTS - 1))

SHELL_STATIC_SUBCMD_SET_CREATE(m_sub_perf_stat,
			       SHELL_CMD_ARG(info, NULL, "Show the shell stat session and events",
					     cmd_perf_stat_info, 1, 0),
			       SHELL_CMD_ARG(start, NULL,
					     "Start a stat session: start -e <provider.event> ...",
					     cmd_perf_stat_start, 3, PERF_STAT_START_OPTIONAL_ARGS),
			       SHELL_CMD_ARG(stop, NULL, "Stop the active stat session",
					     cmd_perf_stat_stop, 1, 0),
			       SHELL_SUBCMD_SET_END);

#if !defined(CONFIG_PROFILING_PERF)
SHELL_SUBCMD_SET_CREATE(m_sub_perf, (perf));
SHELL_CMD_ARG_REGISTER(perf, &m_sub_perf, "Lightweight profiler", NULL, 0, 0);
#endif

SHELL_SUBCMD_ADD((perf), list, NULL, "List providers or provider events", cmd_perf_list, 1, 1);
SHELL_SUBCMD_ADD((perf), stat, &m_sub_perf_stat, "Control counter sessions", NULL, 0, 0);
