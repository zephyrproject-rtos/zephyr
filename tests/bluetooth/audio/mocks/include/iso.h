/*
 * Copyright (c) 2023 Codecoup
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef MOCKS_ISO_H_
#define MOCKS_ISO_H_
#include <stdint.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/iso.h>
#include <zephyr/fff.h>

#if defined(CONFIG_BT_BAP_BROADCAST_SOURCE)
struct bt_iso_big {
	struct bt_iso_chan *bis[CONFIG_BT_BAP_BROADCAST_SRC_STREAM_COUNT];
	uint8_t num_bis;
};
#endif /* CONFIG_BT_BAP_BROADCAST_SOURCE */

void mock_bt_iso_init(void);
void mock_bt_iso_cleanup(void);
int mock_bt_iso_accept(struct bt_conn *conn, uint8_t cig_id, uint8_t cis_id,
		       struct bt_iso_chan **chan);
int mock_bt_iso_disconnected(struct bt_iso_chan *chan, uint8_t err);

DECLARE_FAKE_VALUE_FUNC(int, bt_iso_chan_get_tx_sync, const struct bt_iso_chan *,
			struct bt_iso_tx_info *);
DECLARE_FAKE_VALUE_FUNC(int, bt_iso_remove_data_path, const struct bt_iso_chan *, uint8_t);

#endif /* MOCKS_ISO_H_ */
