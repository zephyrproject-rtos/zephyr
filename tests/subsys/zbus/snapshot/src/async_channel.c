/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/zbus/zbus.h>

/* Keep one channel in another translation unit to exercise linker ordering. */
ZBUS_OBS_DECLARE(snapshot_async);
ZBUS_CHAN_DEFINE(async_chan, uint32_t, NULL, NULL, ZBUS_OBSERVERS(snapshot_async),
		 ZBUS_MSG_INIT(0U));
