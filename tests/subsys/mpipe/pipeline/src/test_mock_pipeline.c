/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/zbus/zbus.h>

#include <zephyr/mpipe/mpipe.h>
#include <zephyr/mpipe/mpipe_fake_src.h>
#include <zephyr/mpipe/mpipe_message.h>
#include <zephyr/mpipe/mpipe_sink.h>
#include <zephyr/mpipe/mpipe_transform.h>

ZBUS_MSG_SUBSCRIBER_DEFINE(test_pipeline_sub);

/* Element IDs (values are arbitrary; only uniqueness within the pipeline matters) */
enum {
	PIPE_ID,
	SRC_ID,
	TRANSFORM_ID,
	SINK_ID,
};

/* Number of buffers the source shall produce before EOS */
#define TEST_BUFS_NUM 10

struct test_mock_pipeline_fixture {
	struct mpipe pipeline;
	struct mpipe_fake_src fake_src;
	struct mpipe_transform transform;
	struct mpipe_sink sink;
};

static void *pipeline_suite_setup(void)
{
	static struct test_mock_pipeline_fixture fixture;

	return &fixture;
}

static void pipeline_before(void *f)
{
	struct test_mock_pipeline_fixture *fix = f;

	memset(fix, 0, sizeof(*fix));

	zassert_ok(mpipe_pipeline_init(&fix->pipeline, PIPE_ID));
	zassert_ok(mpipe_fake_src_init(&fix->fake_src, SRC_ID));
	zassert_ok(mpipe_transform_init(&fix->transform, TRANSFORM_ID));
	zassert_ok(mpipe_sink_init(&fix->sink, SINK_ID));

	/* Set number of buffers to produce before EOS */
	zassert_ok(mpipe_object_set_properties((struct mpipe_object *)&fix->fake_src,
					       MPIPE_PROP_SRC_NUM_BUFS,
					       MPIPE_PROP_INT(TEST_BUFS_NUM), MPIPE_PROP_LIST_END),
		   "Failed to set fake_src MPIPE_PROP_SRC_NUM_BUFS");
}

static void pipeline_after(void *f)
{
	struct test_mock_pipeline_fixture *fix = f;
	struct zbus_channel *bus =
		mpipe_element_get_bus_chan((struct mpipe_element *)&fix->pipeline);

	/* Also runs when the test failed before detaching its own observer. */
	(void)zbus_chan_rm_obs(bus, &test_pipeline_sub, K_FOREVER);
}

ZTEST_SUITE(test_mock_pipeline, NULL, pipeline_suite_setup, pipeline_before, pipeline_after, NULL);

ZTEST_F(test_mock_pipeline, test_pipeline_fake_src_transform_sink)
{
	const struct zbus_channel *chan;
	struct zbus_channel *bus;
	struct mpipe_message msg;

	/* Add all elements to the pipeline */
	zassert_ok(mpipe_bin_add((struct mpipe_bin *)&fixture->pipeline,
				 (struct mpipe_element *)&fixture->fake_src,
				 (struct mpipe_element *)&fixture->transform,
				 (struct mpipe_element *)&fixture->sink, NULL),
		   "Failed to add elements");

	/* Link: fake_src -> transform -> sink */
	zassert_ok(mpipe_element_link((struct mpipe_element *)&fixture->fake_src,
				      (struct mpipe_element *)&fixture->transform,
				      (struct mpipe_element *)&fixture->sink, NULL),
		   "Failed to link elements");

	/* Attach the subscriber to the pipeline bin's channel at runtime. */
	bus = mpipe_element_get_bus_chan((struct mpipe_element *)&fixture->pipeline);
	zassert_ok(zbus_chan_add_obs(bus, &test_pipeline_sub, K_FOREVER),
		   "Failed to add observer to pipeline channel");

	/* Replay: state left by one run must not leak into the next */
	for (int run = 0; run < 3; run++) {
		zassert_ok(mpipe_element_set_state((struct mpipe_element *)&fixture->pipeline,
						   MPIPE_STATE_PLAYING),
			   "run %d failed to start PLAYING", run);

		/* Wait for EOS posted by the sink */
		zassert_ok(zbus_sub_wait_msg(&test_pipeline_sub, &chan, &msg, K_SECONDS(2)),
			   "run %d timed out waiting for a pipeline message", run);
		zassert_equal(msg.type, MPIPE_MESSAGE_EOS, "run %d: expected EOS, got %d", run,
			      msg.type);

		/* Exactly one EOS per run: a second would mean the aggregation leaked */
		zassert_equal(zbus_sub_wait_msg(&test_pipeline_sub, &chan, &msg, K_MSEC(50)),
			      -ENOMSG, "run %d produced more than one message", run);

		/* Bring pipeline back to READY and join the thread */
		zassert_ok(mpipe_element_set_state((struct mpipe_element *)&fixture->pipeline,
						   MPIPE_STATE_READY),
			   "run %d failed to return to READY", run);
	}

	/* Detach the runtime observer */
	zassert_ok(zbus_chan_rm_obs(bus, &test_pipeline_sub, K_FOREVER),
		   "Failed to remove observer from pipeline channel");
}

/* A source whose pad has no peer fails the negotiation with a cause */
ZTEST_F(test_mock_pipeline, test_unlinked_source_is_reported)
{
	zassert_ok(mpipe_bin_add((struct mpipe_bin *)&fixture->pipeline,
				 (struct mpipe_element *)&fixture->fake_src, NULL),
		   "Failed to add the source");

	zassert_equal(mpipe_element_set_state((struct mpipe_element *)&fixture->pipeline,
					      MPIPE_STATE_PAUSED),
		      -ENOTCONN, "a source with no peer was negotiated");
}

/* A pipeline without a source cannot stream: the application is told so on the bus */
ZTEST_F(test_mock_pipeline, test_pipeline_without_source_posts_an_error)
{
	struct mpipe_element *pipeline = (struct mpipe_element *)&fixture->pipeline;
	struct zbus_channel *bus = mpipe_element_get_bus_chan(pipeline);
	const struct zbus_channel *chan;
	struct mpipe_message msg;

	zassert_ok(zbus_chan_add_obs(bus, &test_pipeline_sub, K_FOREVER),
		   "Failed to add observer to pipeline channel");

	zassert_ok(mpipe_element_set_state(pipeline, MPIPE_STATE_PLAYING),
		   "Failed to start PLAYING");

	zassert_ok(zbus_sub_wait_msg(&test_pipeline_sub, &chan, &msg, K_SECONDS(2)),
		   "No message from a pipeline that has nothing to drive");
	zassert_equal(msg.type, MPIPE_MESSAGE_ERROR, "expected an error, got %d", msg.type);
	zassert_equal(msg.code, -ENOENT, "expected -ENOENT, got %d", msg.code);

	zassert_ok(mpipe_element_set_state(pipeline, MPIPE_STATE_READY),
		   "Failed to return to READY");
}

static int failing_query(struct mpipe_pad *pad, struct mpipe_dispatch *query)
{
	ARG_UNUSED(pad);
	ARG_UNUSED(query);

	return -EIO;
}

/* A peer that fails for another reason than a refusal ends the negotiation with its error */
ZTEST_F(test_mock_pipeline, test_a_peer_error_fails_the_negotiation_with_its_cause)
{
	zassert_ok(mpipe_bin_add((struct mpipe_bin *)&fixture->pipeline,
				 (struct mpipe_element *)&fixture->fake_src,
				 (struct mpipe_element *)&fixture->sink, NULL),
		   "Failed to add elements");
	zassert_ok(mpipe_element_link((struct mpipe_element *)&fixture->fake_src,
				      (struct mpipe_element *)&fixture->sink, NULL),
		   "Failed to link elements");

	fixture->sink.sink_pad.query_fn = failing_query;

	zassert_equal(mpipe_element_set_state((struct mpipe_element *)&fixture->pipeline,
					      MPIPE_STATE_PAUSED),
		      -EIO, "the error of the peer was replaced by a refusal");
}
