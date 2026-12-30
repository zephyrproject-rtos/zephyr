/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* A Service Changed indication to a client without robust caching does not
 * complete. The server must keep the range, and indicate it at the next
 * connection.
 */

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/settings/settings.h>

#include "babblekit/flags.h"
#include "babblekit/sync.h"
#include "babblekit/testcase.h"
#include "host/att_internal.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(test_sc_keep, LOG_LEVEL_INF);

#include "bs_bt_utils.h"
#include "sc_common.h"

DEFINE_FLAG_STATIC(flag_read);
DEFINE_FLAG_STATIC(flag_written);

/* The server drops the link this long after the database change. The Service
 * Changed indication is queued 10 ms after the change, so it goes out no later
 * than the request to disconnect, and the confirmation cannot come back.
 */
#define DROP_DELAY K_MSEC(11)

/* Long enough for the Service Changed work to run after a change */
#define SC_WORK_DELAY K_MSEC(100)

static uint16_t ccc_handle;
static uint8_t read_err;

/* ATT requests the server holds, so that no other test is limited by them */
static struct bt_att_req *held[CONFIG_BT_ATT_TX_COUNT];

/* Take the ATT requests, leaving this many free */
static void hold_requests(size_t left)
{
	size_t n = 0U;

	while (n < ARRAY_SIZE(held)) {
		held[n] = bt_att_req_alloc(K_NO_WAIT);
		if (held[n] == NULL) {
			break;
		}

		n++;
	}

	TEST_ASSERT(n == ARRAY_SIZE(held), "Only %zu ATT requests free", n);

	for (size_t i = 0U; i < left; i++) {
		bt_att_req_free(held[--n]);
		held[n] = NULL;
	}
}

static void release_requests(void)
{
	for (size_t i = 0U; i < ARRAY_SIZE(held); i++) {
		if (held[i] != NULL) {
			bt_att_req_free(held[i]);
			held[i] = NULL;
		}
	}
}

/* Server */

static void wait_bonded_client(void)
{
	sc_advertise();
	sc_wait_subscribed();
	WAIT_FOR_FLAG(flag_bonded);
}

void server_keep_drop(void)
{
	sc_setup();
	wait_bonded_client();
	k_sleep(K_SECONDS(1));

	sc_register_service();
	k_sleep(DROP_DELAY);
	sc_disconnect();

	/* The client connects twice more */
	sc_advertise();
	sc_wait_disconnected();
	sc_advertise();
	sc_wait_disconnected();

	TEST_PASS_AND_EXIT("Server done");
}

void server_keep_no_request(void)
{
	sc_setup();
	wait_bonded_client();
	k_sleep(K_SECONDS(1));

	/* Take all ATT requests, so the indication cannot be sent */
	hold_requests(0U);
	sc_register_service();
	k_sleep(SC_WORK_DELAY);
	release_requests();

	sc_wait_disconnected();
	sc_advertise();
	sc_wait_disconnected();

	TEST_PASS_AND_EXIT("Server done");
}

static int count_setting(const char *key, size_t len, settings_read_cb read_cb, void *cb_arg,
			 void *param)
{
	size_t *count = param;

	/* A deleted setting may be reported with no data */
	if (len > 0U) {
		LOG_INF("Setting bt/sc/%s", key);
		(*count)++;
	}

	return 0;
}

static size_t count_sc_settings(void)
{
	size_t count = 0U;
	int err;

	err = settings_load_subtree_direct("bt/sc", count_setting, &count);
	TEST_ASSERT(err == 0, "settings_load_subtree_direct failed (%d)", err);

	return count;
}

/* The same as server_keep_no_request, with a client that pairs without
 * bonding
 */
void server_keep_no_request_unbonded(void)
{
	sc_setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	sc_advertise();
	sc_wait_subscribed();

	/* Take all ATT requests, so the indication cannot be sent */
	hold_requests(0U);
	sc_register_service();
	k_sleep(SC_WORK_DELAY);
	release_requests();
	bk_sync_send();

	/* The client pairs, gets the range and confirms it */
	WAIT_FOR_FLAG(flag_not_bonded);
	sc_wait_disconnected();

	TEST_ASSERT(count_sc_settings() == 0U, "Service Changed stored for an unbonded client");

	TEST_PASS_AND_EXIT("Server done");
}

static uint8_t read_cb(struct bt_conn *conn, uint8_t err, struct bt_gatt_read_params *params,
		       const void *data, uint16_t length)
{
	read_err = err;
	SET_FLAG(flag_read);

	return BT_GATT_ITER_STOP;
}

/* Read from the client. With one ATT request left, this waits until the client
 * has confirmed the restored indication.
 */
static void read_client(void)
{
	static struct bt_gatt_read_params params;
	const struct bt_gatt_attr *attr;
	int err;

	/* Both devices run the same image, so the handle is the same */
	attr = bt_gatt_find_by_uuid(NULL, 0, BT_UUID_GAP_DEVICE_NAME);
	TEST_ASSERT(attr != NULL, "No Device Name characteristic");

	params.func = read_cb;
	params.handle_count = 1;
	params.single.handle = bt_gatt_attr_get_handle(attr);
	params.single.offset = 0;

	UNSET_FLAG(flag_read);
	err = bt_gatt_read(get_g_conn(), &params);
	TEST_ASSERT(err == 0, "bt_gatt_read failed (%d)", err);
	WAIT_FOR_FLAG(flag_read);
	TEST_ASSERT(read_err == 0, "Read returned 0x%02x", read_err);
}

void server_keep_restore(void)
{
	sc_setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	wait_bonded_client();
	sc_wait_disconnected();

	sc_register_service();
	k_sleep(K_SECONDS(1));

	/* The saved range is indicated when the client connects, with the only
	 * ATT request left. The client holds its confirmation until told
	 * otherwise.
	 */
	hold_requests(1U);
	sc_advertise();
	bk_sync_wait();

	/* The indication of this change cannot be sent, as the restored one
	 * holds the last free ATT request. The range is the same as the restored one.
	 */
	sc_unregister_service();
	k_sleep(SC_WORK_DELAY);

	bk_sync_send();
	read_client();
	release_requests();
	sc_disconnect();

	sc_advertise();
	sc_wait_disconnected();

	TEST_PASS_AND_EXIT("Server done");
}

/* Client */

/* A client that does not use robust caching subscribes and bonds */
static void bond(void)
{
	sc_setup();
	sc_connect();
	ccc_handle = sc_subscribe();
	sc_bond();
}

/* Connect again, without encryption, and see what is indicated */
static void reconnect(atomic_val_t count, uint16_t start, uint16_t end)
{
	k_sleep(K_MSEC(500));
	sc_connect();
	k_sleep(K_SECONDS(1));
	sc_expect(count, start, end);
}

void client_keep_drop(void)
{
	bond();
	sc_wait_disconnected();
	sc_expect(1, SC_NEW_SVC_HANDLE, SC_NEW_SVC_HANDLE);

	reconnect(2, BT_ATT_FIRST_ATTRIBUTE_HANDLE, BT_ATT_LAST_ATTRIBUTE_HANDLE);
	sc_disconnect();

	/* Confirmed, so not indicated again */
	reconnect(2, BT_ATT_FIRST_ATTRIBUTE_HANDLE, BT_ATT_LAST_ATTRIBUTE_HANDLE);

	TEST_PASS("Client done");
	disconnect();
}

static void written(struct bt_conn *conn, uint8_t err, struct bt_gatt_write_params *params)
{
	TEST_ASSERT(err == 0, "Write failed (err 0x%02x)", err);

	SET_FLAG(flag_written);
}

/* Write the Service Changed CCC again, as a client may do at any time */
static void write_sc_ccc(void)
{
	static struct bt_gatt_write_params params;
	static uint16_t value = BT_GATT_CCC_INDICATE;
	int err;

	params.func = written;
	params.handle = ccc_handle;
	params.offset = 0;
	params.data = &value;
	params.length = sizeof(value);

	UNSET_FLAG(flag_written);
	err = bt_gatt_write(get_g_conn(), &params);
	TEST_ASSERT(err == 0, "bt_gatt_write failed (%d)", err);
	WAIT_FOR_FLAG(flag_written);
}

void client_keep_no_request(void)
{
	bond();
	k_sleep(K_SECONDS(2));
	sc_expect(0, 0, 0);

	/* The kept range must not change */
	write_sc_ccc();
	sc_disconnect();

	reconnect(1, SC_NEW_SVC_HANDLE, SC_NEW_SVC_HANDLE);

	TEST_PASS("Client done");
	disconnect();
}

void client_keep_no_request_unbonded(void)
{
	sc_setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	bt_set_bondable(false);
	sc_connect();
	(void)sc_subscribe();

	/* Wait for the change that cannot be indicated */
	bk_sync_wait();
	k_sleep(K_MSEC(500));
	sc_expect(0, 0, 0);

	/* The kept range is indicated when the link is encrypted */
	set_security(BT_SECURITY_L2);
	TAKE_FLAG(flag_pairing_complete);
	TAKE_FLAG(flag_not_bonded);
	k_sleep(K_SECONDS(1));
	sc_expect(1, SC_NEW_SVC_HANDLE, SC_NEW_SVC_HANDLE);

	TEST_PASS("Client done");
	disconnect();
}

static void hold_confirmation(void)
{
	/* Only the first indication: the restored one */
	sc_indicated_hook = NULL;

	bk_sync_send();
	bk_sync_wait();
}

void client_keep_restore(void)
{
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	bond();
	sc_disconnect();

	/* Let the server register the service and save the range */
	k_sleep(K_SECONDS(2));

	sc_indicated_hook = hold_confirmation;
	sc_connect();
	sc_wait_disconnected();
	sc_expect(1, SC_NEW_SVC_HANDLE, SC_NEW_SVC_HANDLE);

	/* The change made while the restored indication was waiting */
	reconnect(2, SC_NEW_SVC_HANDLE, SC_NEW_SVC_HANDLE);

	TEST_PASS("Client done");
	disconnect();
}
