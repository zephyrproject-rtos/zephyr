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

#endif /* MOCKS_BAP_UNICAST_CLIENT_H_ */
