/*
 * Copyright (c) 2025 Xiaomi Corporation
 * Copyright (c) 2017-2021 Nordic Semiconductor ASA
 * Copyright (c) 2015-2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

int bt_br_init(void);

void bt_br_discovery_reset(void);

/* Tag a discovery event with the generation current when it enters RX queue. */
void bt_br_discovery_rx_tag(struct net_buf *buf);

void bt_br_discovery_test_before_name_request_set(void (*cb)(void));

bool bt_br_update_sec_level(struct bt_conn *conn);

int bt_br_write_local_name(const char *name);
