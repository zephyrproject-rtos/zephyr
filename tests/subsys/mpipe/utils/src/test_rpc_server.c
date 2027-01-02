/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>

#include <zephyr/mpipe/mpipe.h>
#include <zephyr/mpipe/base/mpipe_app_sink.h>
#include <zephyr/mpipe/base/mpipe_app_src.h>
#include <zephyr/mpipe/utils/mpipe_pipeline_server.h>
#include <zephyr/mpipe/utils/mpipe_rpc_server.h>

enum {
	PIPE_ID,
	SRC_ID,
	SINK_ID,
};

#define SERVED_NUM 2U

/* A pipeline served as a transform: what the client gives comes back as it is */
struct test_served {
	struct mpipe pipeline;
	struct mpipe_app_src app_src;
	struct mpipe_app_sink app_sink;
	struct mpipe_pipeline_server server;
};

struct test_rpc_server_fixture {
	struct test_served served[SERVED_NUM];
	struct mpipe_pipeline_server *pipelines[SERVED_NUM];
	struct mpipe_rpc_server rpc_server;
};

static void *rpc_server_suite_setup(void)
{
	static struct test_rpc_server_fixture fixture;

	return &fixture;
}

static void rpc_server_before(void *f)
{
	struct test_rpc_server_fixture *fix = f;

	memset(fix, 0, sizeof(*fix));

	ARRAY_FOR_EACH_PTR(fix->served, served) {
		zassert_ok(mpipe_pipeline_init(&served->pipeline, PIPE_ID));
		zassert_ok(mpipe_app_src_init(&served->app_src, SRC_ID));
		zassert_ok(mpipe_app_sink_init(&served->app_sink, SINK_ID));
		zassert_ok(mpipe_bin_add((struct mpipe_bin *)&served->pipeline,
					 (struct mpipe_element *)&served->app_src,
					 (struct mpipe_element *)&served->app_sink, NULL));
		zassert_ok(mpipe_element_link((struct mpipe_element *)&served->app_src,
					      (struct mpipe_element *)&served->app_sink, NULL));
		zassert_ok(mpipe_pipeline_server_init(&served->server, &served->pipeline,
						      &served->app_src, &served->app_sink));

		fix->pipelines[served - fix->served] = &served->server;
	}

	mpipe_rpc_server_init(&fix->rpc_server, fix->pipelines, SERVED_NUM, K_NO_WAIT);
}

ZTEST_SUITE(test_rpc_server, NULL, rpc_server_suite_setup, rpc_server_before, NULL, NULL);

/* A function is a pipeline server, and one client element at most has it open */
ZTEST_F(test_rpc_server, test_a_function_is_opened_once)
{
	struct mpipe_rpc_server *server = &fixture->rpc_server;
	uint32_t instance = UINT32_MAX;
	uint32_t other = UINT32_MAX;

	zassert_equal(mpipe_rpc_server_open(server, SERVED_NUM, &instance), -ENOENT,
		      "a function the server does not have was opened");
	zassert_is_null(mpipe_rpc_server_get_pipeline(server, 0),
			"an instance nobody opened has a pipeline server");

	zassert_ok(mpipe_rpc_server_open(server, 0, &instance));
	zassert_equal_ptr(mpipe_rpc_server_get_pipeline(server, instance),
			  &fixture->served[0].server, "the instance is not the first pipeline");

	zassert_equal(mpipe_rpc_server_open(server, 0, &other), -EBUSY,
		      "a second client element opened the same pipeline");

	/* The other pipeline is still free, and it is another instance */
	zassert_ok(mpipe_rpc_server_open(server, 1, &other));
	zassert_not_equal(other, instance);
	zassert_equal_ptr(mpipe_rpc_server_get_pipeline(server, other), &fixture->served[1].server,
			  "the instance is not the second pipeline");
}

/* A call that names an instance nobody opened is refused before it reaches a pipeline */
ZTEST_F(test_rpc_server, test_calls_need_an_open_instance)
{
	struct mpipe_rpc_server *server = &fixture->rpc_server;
	uint8_t in[8] = {0};
	uint8_t out[8];
	uint32_t used = UINT32_MAX;

	zassert_equal(mpipe_rpc_server_process(server, 0, (uintptr_t)in, sizeof(in), (uintptr_t)out,
					       sizeof(out), &used),
		      -EINVAL);
	zassert_equal(used, 0, "a refused call reported output bytes");
	zassert_equal(mpipe_rpc_server_set_state(server, 0, MPIPE_STATE_CHANGE_PAUSED_TO_PLAYING),
		      -EINVAL);
	zassert_equal(mpipe_rpc_server_eos(server, 0), -EINVAL);
	zassert_equal(mpipe_rpc_server_eos(server, SERVED_NUM), -EINVAL);
}

/* The calls of an open instance reach its pipeline server, which answers them */
ZTEST_F(test_rpc_server, test_calls_reach_the_pipeline_server)
{
	struct mpipe_rpc_server *server = &fixture->rpc_server;
	uint8_t in[8] = {0};
	uint8_t out[8];
	uint32_t used = UINT32_MAX;
	uint32_t instance;

	zassert_ok(mpipe_rpc_server_open(server, 1, &instance));

	/* The pipeline has not negotiated: these are the answers of a pipeline server */
	zassert_equal(mpipe_rpc_server_process(server, instance, (uintptr_t)in, sizeof(in),
					       (uintptr_t)out, sizeof(out), &used),
		      -ENOTCONN, "a transform call did not reach the pipeline server");
	zassert_equal(mpipe_rpc_server_process(server, instance, 0U, 0U, (uintptr_t)out,
					       sizeof(out), &used),
		      -ENOTSUP, "a source call was not answered as one");
	zassert_equal(
		mpipe_rpc_server_set_state(server, instance, MPIPE_STATE_CHANGE_PAUSED_TO_PLAYING),
		-ENOTCONN, "a state change did not reach the pipeline server");
	zassert_ok(mpipe_rpc_server_eos(server, instance));
}
