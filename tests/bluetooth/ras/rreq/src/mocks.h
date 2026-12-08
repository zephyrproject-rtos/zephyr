/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TESTS_BLUETOOTH_RAS_RREQ_MOCKS_H_
#define TESTS_BLUETOOTH_RAS_RREQ_MOCKS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/bluetooth/conn.h>

#define MOCK_MAX_CONN  2
#define MOCK_MAX_CHRC  8
#define MOCK_MAX_WRITE 16

struct bt_conn {
	uint8_t index;
	bool connected;
	int refs;
};

/* One characteristic of the simulated server: declaration, value and CCC handles */
struct mock_chrc {
	uint16_t uuid;
	uint16_t decl;
	uint16_t value;
	uint16_t ccc;
	uint8_t props;
	uint8_t ccc_err;
};

/* Simulated RAS server; svc_start 0 means the service is not present */
struct mock_server {
	uint16_t svc_start;
	uint16_t svc_end;
	struct mock_chrc chrc[MOCK_MAX_CHRC];
	size_t chrc_count;
	uint8_t features[8];
	uint16_t features_len;
	uint8_t features_err;
	/* ATT error for the CCC writes that disable a subscription */
	uint8_t disable_err;
};

/* One CCC write sent by the client */
struct mock_ccc_write {
	uint16_t value_handle;
	uint16_t ccc_handle;
	uint16_t value;
};

/* One Control Point write sent by the client */
struct mock_cp_write {
	uint8_t data[8];
	uint16_t len;
};

extern struct bt_conn mock_conns[MOCK_MAX_CONN];
extern struct mock_server mock_srv;
extern struct mock_ccc_write mock_ccc_log[MOCK_MAX_WRITE];
extern size_t mock_ccc_count;
extern struct mock_cp_write mock_cp_log[MOCK_MAX_WRITE];
extern size_t mock_cp_count;
/* Returned by bt_gatt_write_without_response_cb(), 0 by default */
extern int mock_cp_err;

/* Initialize the unit under test, which has no SYS_INIT on the unit_testing platform */
int uut_init(void);

/* Reset the server to the RAS layout 0x10-0x1E, clear the logs, the queue and the subscriptions */
void mock_reset(void);

/* Run the queued GATT procedures, the way the host answers them */
void mock_run(void);

/* Drop the link: subscriptions removed, queued procedures discarded */
void mock_disconnect(uint8_t ci);

/* Deliver a notification or indication of the characteristic with this value handle */
void mock_notify(uint8_t ci, uint16_t value_handle, const void *data, uint16_t len);

#endif /* TESTS_BLUETOOTH_RAS_RREQ_MOCKS_H_ */
