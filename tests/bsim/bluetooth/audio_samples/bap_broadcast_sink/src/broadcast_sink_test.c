/*
 * Copyright (c) 2023 Nordic Semiconductor ASA
 * Copyright (c) 2017-2019 Oticon A/S
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/autoconf.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#include "bs_types.h"
#include "bs_tracing.h"
#include "bs_utils.h"
#include "bstests.h"

#define WAIT_TIME 120 /* Seconds */
#define RESYNC_WAIT_TIME_S 150
#define RESYNC_POLL_PERIOD_US 100000U

#define PASS_THRESHOLD 100 /* Audio packets */
#define RESYNC_RX_THRESHOLD 100U

extern enum bst_result_t bst_result;
extern uint64_t total_rx_iso_packet_count;
extern uint64_t total_rx_iso_lost_error_count;
extern uint32_t started_stream_count;

#define FAIL(...)					\
	do {						\
		bst_result = Failed;			\
		bs_trace_error_time_line(__VA_ARGS__);	\
	} while (0)

#define PASS(...)					\
	do {						\
		bst_result = Passed;			\
		bs_trace_info_time(1, __VA_ARGS__);	\
	} while (0)

static void test_broadcast_sink_sample_init(void)
{
	/* We set an absolute deadline in 30 seconds */
	bst_ticker_set_next_tick_absolute(WAIT_TIME*1e6);
	bst_result = In_progress;
}

static void test_broadcast_sink_sample_tick(bs_time_t HW_device_time)
{
	ARG_UNUSED(HW_device_time);

	/*
	 * If in WAIT_TIME seconds we did not get enough packets through
	 * we consider the test failed
	 */

	bs_trace_info_time(2, "%"PRIu64" packets received, expected >= %i\n",
			   total_rx_iso_packet_count, PASS_THRESHOLD);

	if (total_rx_iso_packet_count >= PASS_THRESHOLD) {
		PASS("broadcast_sink PASSED\n");
		bs_trace_exit("Done, disconnecting from simulation\n");
	} else {
		FAIL("broadcast_sink FAILED (Did not pass after %i seconds)\n",
		     WAIT_TIME);
	}
}

static void test_broadcast_sink_no_loss_tick(bs_time_t HW_device_time)
{
	ARG_UNUSED(HW_device_time);

	bs_trace_info_time(2, "%" PRIu64 " packets received, %" PRIu64 " lost or with errors\n",
			   total_rx_iso_packet_count, total_rx_iso_lost_error_count);

	if (total_rx_iso_packet_count >= PASS_THRESHOLD && total_rx_iso_lost_error_count == 0U) {
		PASS("broadcast_sink_no_loss PASSED\n");
		bs_trace_exit("Done, disconnecting from simulation\n");
	} else {
		FAIL("broadcast_sink_no_loss FAILED (%" PRIu64 " received, %" PRIu64
		     " lost or with errors)\n",
		     total_rx_iso_packet_count, total_rx_iso_lost_error_count);
	}
}

static void test_broadcast_sink_resync_init(void)
{
	bst_ticker_set_period(RESYNC_POLL_PERIOD_US);
	bst_result = In_progress;
}

static void test_broadcast_sink_resync_tick(bs_time_t HW_device_time)
{
	static uint64_t stopped_rx_cnt;
	static bool streams_stopped;

	if (!streams_stopped) {
		if (total_rx_iso_packet_count >= PASS_THRESHOLD && started_stream_count == 0U) {
			bs_trace_info_time(2, "%" PRIu64 " packets received, streams stopped\n",
					   total_rx_iso_packet_count);
			stopped_rx_cnt = total_rx_iso_packet_count;
			streams_stopped = true;
		}
	} else if (started_stream_count > 0U &&
		   (total_rx_iso_packet_count - stopped_rx_cnt) >= RESYNC_RX_THRESHOLD) {
		PASS("broadcast_sink_resync PASSED\n");
		bs_trace_exit("Done, disconnecting from simulation\n");
	}

	if (bst_result == In_progress && HW_device_time >= RESYNC_WAIT_TIME_S * 1e6) {
		FAIL("broadcast_sink_resync FAILED (Did not pass after %i seconds: %" PRIu64
		     " packets, streams stopped %d, %" PRIu64 " packets after re-sync)\n",
		     RESYNC_WAIT_TIME_S, total_rx_iso_packet_count, streams_stopped,
		     total_rx_iso_packet_count - stopped_rx_cnt);
	}
}

static const struct bst_test_instance test_sample[] = {
	{
		.test_id = "bap_broadcast_sink",
		.test_descr = "Test based on the broadcast audio sink sample. "
			      "It expects to be connected to a compatible broadcast audio source, "
			      "waits for " STR(WAIT_TIME) " seconds, and checks how "
			      "many ISO packets have been received correctly",
		.test_pre_init_f = test_broadcast_sink_sample_init,
		.test_tick_f = test_broadcast_sink_sample_tick,
	},
	{
		.test_id = "bap_broadcast_sink_no_loss",
		.test_descr = "Test based on the broadcast audio sink sample. "
			      "It expects to be connected to a compatible broadcast audio source, "
			      "waits for " STR(WAIT_TIME) " seconds, and checks that ISO packets "
			      "have been received and that none was lost or had errors",
		.test_pre_init_f = test_broadcast_sink_sample_init,
		.test_tick_f = test_broadcast_sink_no_loss_tick,
	},
	{
		.test_id = "bap_broadcast_sink_resync",
		.test_descr = "Test based on the broadcast audio sink sample. "
			      "It expects to be connected to a compatible broadcast audio source "
			      "that stops and restarts, and checks that the streams are "
			      "stopped at the stop and that reception resumes after the re-sync, "
			      "within " STR(RESYNC_WAIT_TIME_S) " seconds",
		.test_pre_init_f = test_broadcast_sink_resync_init,
		.test_tick_f = test_broadcast_sink_resync_tick,
	},
	BSTEST_END_MARKER};

struct bst_test_list *test_broadcast_sink_test_install(struct bst_test_list *tests)
{
	tests = bst_add_tests(tests, test_sample);
	return tests;
}
