/*
 * Copyright (c) 2026 Surya Nambiraj
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/net_buf.h>
#include <zephyr/mgmt/mcumgr/mgmt/mgmt.h>
#include <zephyr/mgmt/mcumgr/transport/smp_dummy.h>
#include <zephyr/mgmt/mcumgr/mgmt/callbacks.h>
#include <zephyr/mgmt/mcumgr/grp/os_mgmt/os_mgmt.h>
#include <zcbor_common.h>
#include <zcbor_decode.h>
#include <zcbor_encode.h>
#include <mgmt/mcumgr/util/zcbor_bulk.h>
#include <string.h>
#include <stdlib.h>
#include <zephyr/sys/byteorder.h>
#include <smp_internal.h>
#include "smp_test_util.h"

#define SMP_RESPONSE_WAIT_TIME 3
#define ZCBOR_BUFFER_SIZE 128
#define OUTPUT_BUFFER_SIZE 384
#define ZCBOR_HISTORY_ARRAY_SIZE 8
#define TEST_THREAD_PRIO 5
#define TEST_THREAD_STACK_SIZE 512

static struct net_buf *nb;

static void cleanup_test(void *p)
{
	if (nb != NULL) {
		net_buf_reset(nb);
		net_buf_unref(nb);
		nb = NULL;
	}
}

#define TEST_MAX_THREADS 16

struct taskstat_names {
	uint8_t count;
};

static bool parse_task_entries(zcbor_state_t *state, void *user_data)
{
	struct taskstat_names *names = (struct taskstat_names *)user_data;
	struct zcbor_string name;
	char expected[8];
	int len;

	names->count = 0;

	if (!zcbor_map_start_decode(state)) {
		return false;
	}

	while (!zcbor_array_at_end(state)) {
		zassert_true(names->count < TEST_MAX_THREADS, "More threads than expected");
		zassert_true(zcbor_tstr_decode(state, &name), "Expected thread name key");

		len = snprintf(expected, sizeof(expected), "%u", names->count);
		zassert_equal(name.len, len, "Thread name length mismatch");
		zassert_mem_equal(name.value, expected, len,
				  "Expected thread to be named by its index");

		zassert_true(zcbor_any_skip(state, NULL), "Failed to skip thread entry");
		++names->count;
	}

	return zcbor_map_end_decode(state);
}

ZTEST(os_mgmt_taskstat, test_thread_names_unique)
{
	uint8_t buffer[ZCBOR_BUFFER_SIZE] = { 0 };
	uint8_t buffer_out[OUTPUT_BUFFER_SIZE] = { 0 };
	zcbor_state_t zse[ZCBOR_HISTORY_ARRAY_SIZE] = { 0 };
	zcbor_state_t zsd[ZCBOR_HISTORY_ARRAY_SIZE] = { 0 };
	struct taskstat_names names = { 0 };
	struct smp_hdr *header;
	uint16_t buffer_size = 0;
	size_t decoded = 0;
	bool ok;

	struct zcbor_map_decode_key_val output_decode[] = {
		ZCBOR_MAP_DECODE_KEY_DECODER("tasks", parse_task_entries, &names),
	};

	zcbor_new_encode_state(zse, 2, buffer, ARRAY_SIZE(buffer), 0);
	ok = create_os_mgmt_taskstat_packet(zse, buffer, buffer_out, &buffer_size);
	zassert_true(ok, "Expected packet creation to be successful");

	smp_dummy_enable();
	smp_dummy_clear_state();
	(void)smp_dummy_tx_pkt(buffer_out, buffer_size);
	smp_dummy_add_data();

	zassert_true(smp_dummy_wait_for_data(SMP_RESPONSE_WAIT_TIME),
		     "Expected to receive data but timed out");

	nb = smp_dummy_get_outgoing();
	smp_dummy_disable();

	header = net_buf_pull_mem(nb, sizeof(struct smp_hdr));
	zassert_equal(header->nh_op, MGMT_OP_READ_RSP, "SMP header operation mismatch");
	zassert_equal(header->nh_id, OS_MGMT_ID_TASKSTAT, "SMP header command ID mismatch");

	zcbor_new_decode_state(zsd, ARRAY_SIZE(zsd), nb->data, nb->len, 1, NULL, 0);
	ok = zcbor_map_decode_bulk(zsd, output_decode, ARRAY_SIZE(output_decode), &decoded) == 0;
	zassert_true(ok, "Expected decode to be successful");
	zassert_equal(decoded, 1, "Expected tasks map in response");

	/* 3 same-priority test threads plus at least the test runner thread */
	zassert_true(names.count > 3, "Expected all test threads in response");
}

ZTEST_SUITE(os_mgmt_taskstat, NULL, NULL, NULL, cleanup_test, NULL);

static void test_thread_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sleep(K_FOREVER);
}

K_THREAD_DEFINE(test_thread_a, TEST_THREAD_STACK_SIZE, test_thread_entry, NULL, NULL, NULL,
		TEST_THREAD_PRIO, 0, 0);
K_THREAD_DEFINE(test_thread_b, TEST_THREAD_STACK_SIZE, test_thread_entry, NULL, NULL, NULL,
		TEST_THREAD_PRIO, 0, 0);
K_THREAD_DEFINE(test_thread_c, TEST_THREAD_STACK_SIZE, test_thread_entry, NULL, NULL, NULL,
		TEST_THREAD_PRIO, 0, 0);
