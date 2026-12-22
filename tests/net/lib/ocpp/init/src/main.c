/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/net/ocpp.h>
#include <zephyr/ztest.h>

#define NUM_CONNECTORS 2

static int user_notify_cb(enum ocpp_notify_reason reason, union ocpp_io_value *io,
			  void *user_data)
{
	ARG_UNUSED(reason);
	ARG_UNUSED(io);
	ARG_UNUSED(user_data);

	return -ENOTSUP;
}

/* No central system listens, the library keeps trying to connect to it */
ZTEST(ocpp_init, test_init_and_open_sessions)
{
	struct ocpp_cp_info cpi = {
		.model = "basic",
		.vendor = "zephyr",
		.num_of_con = NUM_CONNECTORS,
	};
	struct ocpp_cs_info csi = {
		.cs_ip = "127.0.0.1",
		.ws_url = "/ocpp/zephyr",
		.port = 8180,
		.sa_family = NET_AF_INET,
	};
	ocpp_session_handle_t sessions[NUM_CONNECTORS] = { NULL };
	int ret;

	ret = ocpp_init(&cpi, &csi, user_notify_cb, NULL);
	zassert_ok(ret, "ocpp_init() failed (%d)", ret);

	/* Let the library open its internal session first */
	k_sleep(K_MSEC(500));

	ARRAY_FOR_EACH(sessions, i) {
		ret = ocpp_session_open(&sessions[i]);
		zexpect_ok(ret, "session %zu not opened (%d)", i, ret);
	}

	ARRAY_FOR_EACH(sessions, i) {
		ocpp_session_close(sessions[i]);
	}
}

ZTEST_SUITE(ocpp_init, NULL, NULL, NULL, NULL, NULL);
