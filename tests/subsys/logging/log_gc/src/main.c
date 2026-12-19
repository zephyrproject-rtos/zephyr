/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright 2026 Mohammed El Amrani
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log_ctrl.h>
#include <zephyr/logging/log_internal.h>
#include <zephyr/ztest.h>

#include <string.h>

#include "test_modules.h"

#define USED_A_MODULE_NAME "log_gc_a_used"
#define USED_MODULE_NAME   "log_gc_used"

ZTEST(log_gc, test_unused_module_metadata_is_collected)
{
	const uint32_t source_count = log_src_cnt_get(Z_LOG_LOCAL_DOMAIN_ID);
	int id_a, id_used;

	log_gc_a_used_module_run();
	log_gc_used_module_run();

	zassert_equal(source_count, 2U, "Expected two log sources, got %u", source_count);

	id_a    = log_source_id_get(USED_A_MODULE_NAME);
	id_used = log_source_id_get(USED_MODULE_NAME);

	zassert_equal(id_a,    0, "Unexpected source ID for %s: %d", USED_A_MODULE_NAME, id_a);
	zassert_equal(id_used, 1, "Unexpected source ID for %s: %d", USED_MODULE_NAME,   id_used);
	zassert_equal(log_source_id_get("log_gc_unused"), -1,
		      "Unused source is still registered");

#if defined(CONFIG_LOG_RUNTIME_FILTERING)
	{
		const volatile struct log_source_anchor *anchor_a    = log_gc_a_used_anchor();
		const volatile struct log_source_anchor *anchor_used = log_gc_used_anchor();
		uint32_t dynamic_count =
			TYPE_SECTION_END(log_dynamic) - TYPE_SECTION_START(log_dynamic);

		zassert_equal(dynamic_count, source_count,
			      "log_dynamic count %u != log_const count %u",
			      dynamic_count, source_count);

		z_log_runtime_filters_init();

		zassert_equal(log_const_source_id(anchor_a->const_data),
			      log_dynamic_source_id(anchor_a->dynamic_data),
			      "log_gc_a_used: const/dynamic index mismatch");
		zassert_equal(log_const_source_id(anchor_used->const_data),
			      log_dynamic_source_id(anchor_used->dynamic_data),
			      "log_gc_used: const/dynamic index mismatch");
	}
#endif
}

ZTEST_SUITE(log_gc, NULL, NULL, NULL, NULL, NULL);
