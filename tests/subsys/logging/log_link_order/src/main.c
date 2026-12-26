/*
 * Copyright (c) 2021 Nordic Semiconductor
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Test log links
 *
 */

#include <zephyr/tc_util.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/logging/log_backend.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/logging/log_internal.h>
#include <zephyr/logging/log_link.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/iterable_sections.h>
#include <stdbool.h>

LOG_MODULE_REGISTER(test);

static log_timestamp_t timestamp;

static void process(const struct log_backend *const backend,
			union log_msg_generic *msg)
{

}

static void panic(const struct log_backend *const backend)
{

}

const struct log_backend_api log_backend_test_api = {
	.process = process,
	.panic = panic
};

LOG_BACKEND_DEFINE(backend1, log_backend_test_api, false);

static log_timestamp_t timestamp_get(void)
{
	return timestamp++;
}

static void log_setup(void)
{
	uint8_t offset = 0;
	int err;

	log_init();

	timestamp = 0;
	err = log_set_timestamp_func(timestamp_get, 0);
	zassert_equal(err, 0);

	(void)z_log_links_activate(0xFFFFFFFF, &offset);

	log_backend_enable(&backend1, NULL, LOG_LEVEL_DBG);
}

extern struct log_link_api mock_log_link_api;

/* Sorts alphabetically before log_buffer to catch section index skew. */
LOG_LINK_DEF(a_zero_link, mock_log_link_api, 0, NULL);
LOG_LINK_DEF(mock_link1, mock_log_link_api, 0, NULL);
LOG_LINK_DEF(mock_link2, mock_log_link_api, 512, NULL);
LOG_LINK_DEF(mock_link3, mock_log_link_api, 1024, NULL);

static void check_msg(int exp_timestamp, int line)
{
	union log_msg_generic *msg;
	k_timeout_t t;

	msg = z_log_msg_claim(&t);

	if (exp_timestamp < 0) {
		zassert_equal(msg, NULL, "%d: Unexpected msg", line);
		return;
	}

	zassert_true(msg != NULL, "%d: Unexpected msg", line);
	zassert_equal(msg->log.hdr.timestamp, exp_timestamp, "%d: got:%d, exp:%d",
			line, (int)msg->log.hdr.timestamp, exp_timestamp);

	z_log_msg_free(msg);
}

#define CHECK_MSG(t) check_msg(t, __LINE__)

ZTEST(log_link_order, test_log_only_local)
{
	struct log_msg log2;
	struct log_msg *log1;

	log1 = z_log_msg_alloc(sizeof(struct log_msg) / sizeof(int));
	log1->hdr.desc.type = Z_LOG_MSG_LOG;
	log1->hdr.desc.package_len = 0;
	log1->hdr.desc.data_len = 0;

	/* Commit local message. */
	z_log_msg_commit(log1);

	log2.hdr.desc.type = Z_LOG_MSG_LOG;
	log2.hdr.desc.package_len = 0;
	log2.hdr.desc.data_len = 0;

	log2.hdr.timestamp = timestamp_get();

	z_log_msg_enqueue(&mock_link1, &log2, sizeof(log2));

	CHECK_MSG(0);
	CHECK_MSG(1);
	CHECK_MSG(-1);
}

ZTEST(log_link_order, test_log_local_unordered)
{
	struct log_msg *log1;
	struct log_msg log2;

	/* Get timestamp for second message before first. Simulate that it is
	 * taken by remote.
	 */
	log_timestamp_t t = timestamp_get();

	log1 = z_log_msg_alloc(sizeof(struct log_msg) / sizeof(int));

	log1->hdr.desc.package_len = 0;
	log1->hdr.desc.data_len = 0;

	/* Commit local message. */
	z_log_msg_commit(log1);

	/* Simulate receiving of remote message. It is enqueued later but with
	 * earlier timestamp.
	 */
	log2.hdr.desc.type = Z_LOG_MSG_LOG;
	log2.hdr.timestamp = t;
	log2.hdr.desc.package_len = 0;
	log2.hdr.desc.data_len = 0;

	z_log_msg_enqueue(&mock_link1, &log2, sizeof(log2));

	CHECK_MSG(1);
	CHECK_MSG(0);
	CHECK_MSG(-1);
}

ZTEST(log_link_order, test_log_one_remote_ordering)
{
	struct log_msg *log1;
	struct log_msg log2;

	/* Get timestamp for second message before first. Simulate that it is
	 * taken by remote.
	 */
	log_timestamp_t t = timestamp_get();

	log1 = z_log_msg_alloc(sizeof(struct log_msg) / sizeof(int));

	log1->hdr.desc.package_len = 0;
	log1->hdr.desc.data_len = 0;

	/* Commit local message. */
	z_log_msg_commit(log1);

	/* Simulate receiving of remote message. It is enqueued later but with
	 * earlier timestamp. However, it is enqueued to link with dedicated buffer
	 * thus when processing, earliest from the buffers is taken
	 */

	log2.hdr.timestamp = t;
	log2.hdr.desc.type = Z_LOG_MSG_LOG;
	log2.hdr.desc.package_len = 0;
	log2.hdr.desc.data_len = 0;

	/* link2 has dedicated buffer. */
	z_log_msg_enqueue(&mock_link2, &log2, sizeof(log2));

	log2.hdr.timestamp = timestamp_get();
	/* link2 has dedicated buffer. Log another message with the latest timestamp. */
	z_log_msg_enqueue(&mock_link2, &log2, sizeof(log2));

	CHECK_MSG(0);
	CHECK_MSG(1);
	CHECK_MSG(2);
	CHECK_MSG(-1);
}

ZTEST(log_link_order, test_zero_buf_links_omit_mpsc_pbuf)
{
	struct log_msg msg = { 0 };
	size_t buf_cnt = 0;
	size_t ptr_cnt = 0;

	zassert_is_null(a_zero_link.mpsc_pbuf);
	zassert_is_null(mock_link1.mpsc_pbuf);
	zassert_not_null(mock_link2.mpsc_pbuf);
	zassert_not_null(mock_link3.mpsc_pbuf);

	STRUCT_SECTION_COUNT(log_mpsc_pbuf, &buf_cnt);
	STRUCT_SECTION_COUNT(log_msg_ptr, &ptr_cnt);
	zassert_equal(buf_cnt, ptr_cnt);
	zassert_equal(buf_cnt, 3);

	msg.hdr.desc.type = Z_LOG_MSG_LOG;

	msg.hdr.timestamp = 20;
	z_log_msg_enqueue(&mock_link3, &msg, sizeof(msg));
	/* Verify pending reaches the trailing buffer before enqueuing local log. */
	zassert_true(z_log_msg_pending());

	msg.hdr.timestamp = 10;
	z_log_msg_enqueue(&a_zero_link, &msg, sizeof(msg));

	msg.hdr.timestamp = 15;
	z_log_msg_enqueue(&mock_link2, &msg, sizeof(msg));

	CHECK_MSG(10);
	CHECK_MSG(15);
	CHECK_MSG(20);
	CHECK_MSG(-1);
	zassert_false(z_log_msg_pending());
}

extern void unordered_notify(void);

ZTEST(log_link_order, test_empty_claim_does_not_mark_unordered)
{
	struct log_msg msg = { 0 };
	union log_msg_generic *claimed;
	k_timeout_t backoff;

	/*
	 * Reset both prev_timestamp and unordered_cnt regardless of test order:
	 * drain pending messages, claim a timestamp-0 message so the warning
	 * emitted by unordered_notify() at timestamp 0 is not counted unordered.
	 */
	while ((claimed = z_log_msg_claim(&backoff)) != NULL) {
		z_log_msg_free(claimed);
	}
	msg.hdr.desc.type = Z_LOG_MSG_LOG;
	msg.hdr.timestamp = 0;
	z_log_msg_enqueue(&mock_link2, &msg, sizeof(msg));
	CHECK_MSG(0);

	unordered_notify();
	while ((claimed = z_log_msg_claim(&backoff)) != NULL) {
		z_log_msg_free(claimed);
	}

	msg.hdr.timestamp = 100;
	z_log_msg_enqueue(&mock_link2, &msg, sizeof(msg));
	CHECK_MSG(100);

	/* Empty claim must leave prev_timestamp at 100, not UINT64_MAX. */
	CHECK_MSG(-1);

	msg.hdr.timestamp = 101;
	z_log_msg_enqueue(&mock_link2, &msg, sizeof(msg));
	CHECK_MSG(101);
	CHECK_MSG(-1);

	k_sleep(K_MSEC(CONFIG_LOG_FAILURE_REPORT_PERIOD + 1));
	zassert_false(log_process());
	CHECK_MSG(-1);
}

static void before(void *data)
{
	ARG_UNUSED(data);

	log_setup();
}

ZTEST_SUITE(log_link_order, NULL, NULL, before, NULL, NULL);
