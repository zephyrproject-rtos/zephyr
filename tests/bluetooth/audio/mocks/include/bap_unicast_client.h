/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef MOCKS_BAP_UNICAST_CLIENT_H_
#define MOCKS_BAP_UNICAST_CLIENT_H_

#include <stdbool.h>

#include <zephyr/bluetooth/audio/bap.h>

/* The next bt_bap_unicast_client_disable() of stream fails with err */
void mock_bap_unicast_client_set_disable_err(const struct bt_bap_stream *stream, int err);
void mock_bap_unicast_client_set_started_before_connected(bool enabled);
/* The next bt_bap_unicast_client_start() of stream responds with rsp_code instead of Success */
void mock_bap_unicast_client_set_start_rsp_code(const struct bt_bap_stream *stream,
						enum bt_bap_ascs_rsp_code rsp_code);
/* Sink ASEs do not auto-transition to Streaming on connect; call
 * mock_bap_unicast_client_trigger_sink_started() to do so explicitly.
 */
void mock_bap_unicast_client_set_defer_sink_started(bool enabled);
void mock_bap_unicast_client_trigger_sink_started(struct bt_bap_stream *stream);
/* Called from bt_bap_unicast_client_start(), after all registered start() listeners have run
 * (so any CAP-internal control point callback has already been processed) and before the
 * stream's own state is updated and its started() callback is invoked. NULL disables the hook.
 */
void mock_bap_unicast_client_set_start_response_hook(
	void (*hook)(struct bt_bap_stream *stream));

#endif /* MOCKS_BAP_UNICAST_CLIENT_H_ */
