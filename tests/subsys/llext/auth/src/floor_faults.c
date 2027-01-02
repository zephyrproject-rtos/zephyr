/*
 * Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <psa/internal_trusted_storage.h>
#include <zephyr/llext/auth.h>
#include <zephyr/llext/buf_loader.h>
#include <zephyr/llext/llext.h>
#include <zephyr/psa/its_ids.h>
#include <zephyr/ztest.h>

#include "its_store.h"

static enum llext_auth_outcome last_outcome;

static void on_event(const struct llext_auth_event *evt)
{
	last_outcome = evt->outcome;
}

LLEXT_AUTH_EVENT_HANDLER_DEFINE(test_handler, on_event);

static void expect_storage_error(void)
{
	static const uint8_t answer_ok[] = {
#include "answer_ok.inc"
	};
	static uint8_t img[sizeof(answer_ok)] __aligned(8);
	struct llext_buf_loader buf_loader = LLEXT_TEMPORARY_BUF_LOADER(img, sizeof(img));
	struct llext_load_param param = LLEXT_LOAD_PARAM_DEFAULT;
	struct llext *ext;

	memcpy(img, answer_ok, sizeof(img));
	last_outcome = LLEXT_AUTH_ACCEPTED;
	zassert_equal(llext_load(&buf_loader.loader, "answer", &ext, &param), -EIO);
	zassert_equal(last_outcome, LLEXT_AUTH_STORAGE, "outcome %s",
		      llext_auth_outcome_str(last_outcome));
	zassert_is_null(ext);
}

/* One test, as the corrupt slot must be read by a cold floor cache */
ZTEST(llext_auth_floor_faults, test_fail_closed)
{
	static const uint8_t garbage[] = {0x01U, 0x02U, 0x03U};

	its_store_fail_reads(true);
	expect_storage_error();
	its_store_fail_reads(false);

	/* The read error was not cached, so the next lookup reads the slot */
	zassert_equal(psa_its_set(ZEPHYR_PSA_LLEXT_AUTH_ITS_UID_RANGE_BEGIN + 1U, sizeof(garbage),
				  garbage, 0),
		      PSA_SUCCESS);
	expect_storage_error();
	expect_storage_error();
}

ZTEST_SUITE(llext_auth_floor_faults, NULL, NULL, NULL, NULL, NULL);
