/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* A Service Changed confirmation makes a client that uses robust caching
 * change-aware only if the indications that it confirmed cover every change
 * made before it. A confirmation of an older indication is not enough.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/sys/atomic.h>

#include "bs_types.h"
#include "bs_pc_backchannel.h"
#include "bsim_args_runner.h"
#include "babblekit/flags.h"
#include "babblekit/sync.h"
#include "babblekit/testcase.h"
#include "host/att_internal.h"
#include "host/gatt_internal.h"
#include "host/settings.h"

#include "bs_bt_utils.h"
#include "sc_common.h"

DEFINE_FLAG_STATIC(flag_held);

/* Handle of the second service the server registers. The first one is at
 * SC_NEW_SVC_HANDLE.
 */
#define SVC_B_HANDLE 0x0110
#define SVC_C_HANDLE 0x0120

/* Connections of the server in the test with two clients */
static struct bt_conn *conns[2];
static bool read_on_connect;
static atomic_t hold_next;
static atomic_t sc_hold;

/* Service Changed dispatches seen by the server, and how many connections the
 * last one was queued to
 */
static atomic_t dispatch_count;
static atomic_t dispatch_accepted;

/* Dispatches before the first change of a test, such as the one at boot */
static atomic_val_t dispatch_base;

static struct bt_gatt_attr attrs_b[] = {
	BT_GATT_PRIMARY_SERVICE(BT_UUID_DECLARE_16(0xfff1)),
};

static struct bt_gatt_service svc_b = BT_GATT_SERVICE(attrs_b);

static struct bt_gatt_attr attrs_c[] = {
	BT_GATT_PRIMARY_SERVICE(BT_UUID_DECLARE_16(0xfff2)),
};

static struct bt_gatt_service svc_c = BT_GATT_SERVICE(attrs_c);

void bt_testing_gatt_sc_dispatch(uint8_t accepted)
{
	atomic_set(&dispatch_accepted, accepted);
	atomic_inc(&dispatch_count);
}

bool bt_testing_gatt_sc_hold(void)
{
	return atomic_get(&sc_hold) != 0;
}

bool bt_testing_att_hold_confirm(struct bt_conn *conn, uint16_t handle)
{
	if (!atomic_cas(&hold_next, 1, 0)) {
		return false;
	}

	SET_FLAG(flag_held);

	return true;
}

/* Called before the connection callbacks of bs_bt_utils.c */
static void connected(struct bt_conn *conn, uint8_t err)
{
	if (err != 0) {
		return;
	}

	for (size_t i = 0; i < ARRAY_SIZE(conns); i++) {
		if (conns[i] == NULL) {
			conns[i] = bt_conn_ref(conn);
			break;
		}
	}

	if (read_on_connect) {
		/* Queued before any indication on this link can be confirmed */
		sc_read_name(conn);
	}
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	for (size_t i = 0; i < ARRAY_SIZE(conns); i++) {
		if (conns[i] == conn) {
			bt_conn_unref(conns[i]);
			conns[i] = NULL;
		}
	}
}

static void setup(void)
{
	static struct bt_conn_cb conn_cb = {
		.connected = connected,
		.disconnected = disconnected,
	};
	int err;

	sc_setup();

	err = bt_conn_cb_register(&conn_cb);
	TEST_ASSERT(err == 0, "bt_conn_cb_register failed (%d)", err);
}

/* Server */

static void register_svc_b(void)
{
	int err;

	attrs_b[0].handle = SVC_B_HANDLE;
	err = bt_gatt_service_register(&svc_b);
	TEST_ASSERT(err == 0, "bt_gatt_service_register failed (%d)", err);
}

/* Count the dispatches from now on */
static void start_dispatch_count(void)
{
	dispatch_base = atomic_get(&dispatch_count);
}

/* Wait until the Service Changed work has run n times since
 * start_dispatch_count()
 */
static void wait_dispatch(atomic_val_t n, atomic_val_t accepted)
{
	while ((atomic_get(&dispatch_count) - dispatch_base) < n) {
		k_sleep(K_MSEC(1));
	}

	TEST_ASSERT((atomic_get(&dispatch_count) - dispatch_base) == n,
		    "%ld dispatches, expected %ld", atomic_get(&dispatch_count) - dispatch_base, n);
	TEST_ASSERT(atomic_get(&dispatch_accepted) == accepted,
		    "Dispatch sent to %ld connections, expected %ld",
		    atomic_get(&dispatch_accepted), accepted);
}

static void expect_unaware(struct bt_conn *conn)
{
	TEST_ASSERT(!bt_gatt_change_aware(conn, false), "Client is change-aware");
}

/* Wait for the confirmation of a client to make it change-aware */
static void wait_aware(struct bt_conn *conn)
{
	for (int i = 0; (i < 200) && !bt_gatt_change_aware(conn, false); i++) {
		k_sleep(K_MSEC(10));
	}

	TEST_ASSERT(bt_gatt_change_aware(conn, false), "Client did not become change-aware");
}

/* Read from the client. ATT handles the PDUs of a bearer in order, so once
 * this completes, a confirmation that the client sent before is handled.
 */
static void read_client(void)
{
	sc_read_name(get_g_conn());
	sc_expect_read(BT_ATT_ERR_SUCCESS);
}

static void wait_bonded_client(void)
{
	sc_advertise();
	sc_wait_subscribed();
	WAIT_FOR_FLAG(flag_bonded);
	k_sleep(K_SECONDS(1));
	start_dispatch_count();
}

/* The client checks that it is change-unaware on its next connection, then
 * disconnects
 */
static void server_end(void)
{
	sc_advertise();
	sc_wait_disconnected();

	/* The client has passed: end the simulation */
	TEST_PASS_AND_EXIT("Server done");
}

/* The client confirms the indication of A only after B is registered */
void server_aware_live(void)
{
	setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	wait_bonded_client();

	sc_register_service();
	wait_dispatch(1, 1);
	bk_sync_wait();

	/* Waits for the indication of A to complete */
	register_svc_b();
	k_sleep(K_MSEC(100));
	bk_sync_send();

	/* B is sent once A is confirmed, which does not cover B */
	wait_dispatch(2, 1);
	expect_unaware(get_g_conn());
	bk_sync_wait();
	expect_unaware(get_g_conn());
	sc_disconnect();

	server_end();
}

/* A cannot be sent, then the client confirms the indication of B */
void server_aware_fail(void)
{
	setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	wait_bonded_client();

	/* Take all ATT requests, so the indication of A cannot be sent */
	sc_hold_requests(0U);
	sc_register_service();
	wait_dispatch(1, 0);
	sc_release_requests();

	register_svc_b();
	wait_dispatch(2, 1);
	bk_sync_wait();
	read_client();
	expect_unaware(get_g_conn());
	sc_disconnect();

	server_end();
}

/* B cannot be sent while the client holds the restored indication of A */
void server_aware_restore(void)
{
	setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	wait_bonded_client();
	sc_wait_disconnected();

	sc_register_service();
	k_sleep(K_SECONDS(1));

	/* The saved range of A is indicated when the client connects, with the
	 * only ATT request left
	 */
	sc_hold_requests(1U);
	sc_advertise();
	bk_sync_wait();

	register_svc_b();
	wait_dispatch(2, 0);
	bk_sync_send();

	/* With no ATT request free, this waits for the client to confirm A */
	bk_sync_wait();
	read_client();
	sc_release_requests();
	expect_unaware(get_g_conn());
	sc_disconnect();

	server_end();
}

/* The test with two clients: device 0 is the server, devices 1 and 2 are the
 * clients. Each client has a backchannel to the server only.
 */
#define BC_MSG_SIZE 1

static void setup_two(void)
{
	uint self = get_device_nbr();
	uint server_peers[] = {1, 2};
	uint server_chans[] = {1, 2};
	uint client_peers[] = {0};
	uint client_chans[] = {self};
	uint *ch;

	setup();

	if (self == 0) {
		ch = bs_open_back_channel(self, server_peers, server_chans,
					  ARRAY_SIZE(server_peers));
	} else {
		ch = bs_open_back_channel(self, client_peers, client_chans,
					  ARRAY_SIZE(client_peers));
	}

	TEST_ASSERT(ch != NULL, "Failed to open backchannels");
}

/* Backchannel to the server on a client, or to client 1 or 2 on the server */
static uint bc_index(uint peer)
{
	return (get_device_nbr() == 0) ? (peer - 1) : 0;
}

static void bc_send(uint peer)
{
	uint8_t msg[BC_MSG_SIZE] = {0};

	bs_bc_send_msg(bc_index(peer), msg, sizeof(msg));
}

static void bc_wait(uint peer)
{
	uint8_t msg[BC_MSG_SIZE];
	int ret;

	while ((ret = bs_bc_is_msg_received(bc_index(peer))) == 0) {
		k_sleep(K_MSEC(1));
	}

	TEST_ASSERT(ret > 0, "Backchannel to device %u closed", peer);
	bs_bc_receive_msg(bc_index(peer), msg, sizeof(msg));
}

static void wait_subscribed_conn(struct bt_conn *conn)
{
	const struct bt_gatt_attr *sc_attr;

	sc_attr = bt_gatt_find_by_uuid(NULL, 0, BT_UUID_GATT_SC);
	TEST_ASSERT(sc_attr != NULL, "No Service Changed characteristic");

	while (!bt_gatt_is_subscribed(conn, sc_attr, BT_GATT_CCC_INDICATE)) {
		k_sleep(K_MSEC(10));
	}
}

/* A change makes both clients change-unaware. The indication of it is sent
 * later, from the Service Changed work.
 */
static void expect_unaware_two(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(conns); i++) {
		TEST_ASSERT(!bt_gatt_change_aware(conns[i], false), "Client %zu is change-aware",
			    i + 1);
	}
}

/* Client 1 confirms the indication of A only after B is queued to it, while
 * client 2 confirms each indication at once
 */
void server_aware_two(void)
{
	setup_two();

	/* Client 1 bonds, client 2 does not */
	sc_advertise();
	wait_subscribed_conn(conns[0]);
	WAIT_FOR_FLAG(flag_bonded);

	bc_send(2);
	sc_start_advertising();
	while (conns[1] == NULL) {
		k_sleep(K_MSEC(10));
	}

	wait_subscribed_conn(conns[1]);
	TEST_ASSERT(!bt_le_bond_exists(BT_ID_DEFAULT, bt_conn_get_dst(conns[1])),
		    "Client 2 is bonded");

	/* Both clients are ready, client 1 holds the next confirmation */
	bc_wait(1);
	bc_wait(2);
	start_dispatch_count();

	sc_register_service();
	expect_unaware_two();
	wait_dispatch(1, 2);
	wait_aware(conns[1]);
	bc_wait(1);
	TEST_ASSERT(!bt_gatt_change_aware(conns[0], false), "Client 1 is change-aware");

	/* Client 2 confirmed A, so B is sent at once: to client 1 it is queued
	 * after A
	 */
	register_svc_b();
	expect_unaware_two();
	wait_dispatch(2, 2);
	wait_aware(conns[1]);
	bc_send(1);

	/* Client 1 confirmed A and holds B */
	bc_wait(1);
	TEST_ASSERT(!bt_gatt_change_aware(conns[0], false), "Client 1 is change-aware");
	bc_send(1);

	/* Client 1 confirmed B. The clients have passed, and disconnect. */
	wait_aware(conns[0]);
	bc_send(1);
	bc_send(2);

	while ((conns[0] != NULL) || (conns[1] != NULL)) {
		k_sleep(K_MSEC(10));
	}

	TEST_PASS_AND_EXIT("Server done");
}

/* A late confirmation of A, from client 1, must not end the dispatch of B,
 * which client 2 has not confirmed yet: C is sent only after that
 */
void server_aware_stale(void)
{
	int err;

	setup_two();

	sc_advertise();
	wait_subscribed_conn(conns[0]);

	bc_send(2);
	sc_start_advertising();
	while (conns[1] == NULL) {
		k_sleep(K_MSEC(10));
	}

	wait_subscribed_conn(conns[1]);

	/* Client 1 holds the next confirmation */
	bc_wait(1);
	bc_wait(2);
	start_dispatch_count();

	/* Client 2 confirms A at once, then holds the next confirmation */
	sc_register_service();
	wait_dispatch(1, 2);
	bc_wait(1);
	bc_wait(2);

	register_svc_b();
	wait_dispatch(2, 2);

	/* Client 2 holds B */
	bc_wait(2);

	attrs_c[0].handle = SVC_C_HANDLE;
	err = bt_gatt_service_register(&svc_c);
	TEST_ASSERT(err == 0, "bt_gatt_service_register failed (%d)", err);
	k_sleep(K_MSEC(100));
	wait_dispatch(2, 2);

	/* Client 1 confirms A and holds B, which is sent to it after A */
	bc_send(1);
	bc_wait(1);
	k_sleep(K_MSEC(100));
	wait_dispatch(2, 2);

	/* Client 2 confirms B: C is sent */
	bc_send(2);
	wait_dispatch(3, 2);

	/* Client 1 confirms B */
	bc_send(1);

	/* Both clients got C. They have passed, and disconnect. */
	bc_wait(1);
	bc_wait(2);
	bc_send(1);
	bc_send(2);

	while ((conns[0] != NULL) || (conns[1] != NULL)) {
		k_sleep(K_MSEC(10));
	}

	TEST_PASS_AND_EXIT("Server done");
}

/* First boot of the reboot tests: a client with robust caching bonds and
 * disconnects, then A is registered, so that its range is saved for the client
 */
void server_aware_boot_1(void)
{
	setup();
	wait_bonded_client();
	sc_wait_disconnected();

	sc_register_service();

	/* Let the hash and the saved range be stored */
	k_sleep(K_SECONDS(1));

	/* The client has passed: end the simulation */
	TEST_PASS_AND_EXIT("Server done");
}

/* Wait for the server to handle the encryption, which may queue Service
 * Changed work, then check that no dispatch was made to all peers for it
 */
static void expect_no_dispatch_since(atomic_val_t n)
{
	while (bt_conn_get_security(get_g_conn()) < BT_SECURITY_L2) {
		k_sleep(K_MSEC(1));
	}

	k_sleep(K_MSEC(200));
	TEST_ASSERT(atomic_get(&dispatch_count) - dispatch_base == n,
		    "Service Changed dispatched to all peers at encryption");
}

static void expect_no_dispatch(void)
{
	expect_no_dispatch_since(0);
}

/* The client bonds, then connects again without encrypting the link */
static void server_reconnected_unencrypted(void)
{
	setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	wait_bonded_client();
	sc_wait_disconnected();

	start_dispatch_count();
	sc_advertise();
	bk_sync_wait();
	TEST_ASSERT(bt_conn_get_security(get_g_conn()) < BT_SECURITY_L2, "Link encrypted");
}

/* The client holds the indication of A when it encrypts the link: that covers
 * the current database, so no full range is queued behind it
 */
void server_aware_encrypt_pending(void)
{
	server_reconnected_unencrypted();

	sc_register_service();
	wait_dispatch(1, 1);

	/* The client holds A and encrypted */
	bk_sync_wait();
	expect_no_dispatch_since(1);
	expect_unaware(get_g_conn());
	bk_sync_send();

	wait_aware(get_g_conn());
	bk_sync_send();
	sc_wait_disconnected();
	TEST_ASSERT(atomic_get(&dispatch_count) - dispatch_base == 1, "Service Changed dispatched");

	TEST_PASS_AND_EXIT("Server done");
}

/* A is held back from being dispatched when the client encrypts the link:
 * the full range covers A, and confirming it makes the client change-aware
 */
void server_aware_encrypt_held(void)
{
	server_reconnected_unencrypted();

	atomic_set(&sc_hold, 1);
	sc_register_service();
	k_sleep(K_MSEC(200));
	expect_unaware(get_g_conn());
	bk_sync_send();

	/* The client encrypted and holds the full range */
	bk_sync_wait();
	expect_no_dispatch();
	expect_unaware(get_g_conn());
	bk_sync_send();

	wait_aware(get_g_conn());
	bk_sync_send();
	sc_wait_disconnected();

	atomic_set(&sc_hold, 0);
	bt_testing_gatt_sc_release();

	TEST_PASS_AND_EXIT("Server done");
}

/* The client set only a Reserved bit in the Service Changed CCC. It does not
 * get Service Changed when it encrypts, even with the subscription not
 * enforced.
 */
void server_aware_encrypt_reserved(void)
{
	setup();
	sc_advertise();
	WAIT_FOR_FLAG(flag_bonded);
	sc_wait_disconnected();

	sc_register_service();
	k_sleep(K_SECONDS(1));

	sc_advertise();
	sc_wait_disconnected();

	TEST_PASS_AND_EXIT("Server done");
}

/* As server_aware_boot_1, then delete the range saved for the client from the
 * settings, as for a bond made before it was stored with the subscription
 */
void server_aware_missing_1(void)
{
	bt_addr_le_t peer;
	int err;

	setup();
	wait_bonded_client();
	sc_wait_disconnected();

	sc_register_service();
	k_sleep(K_SECONDS(1));

	sc_bonded_peer(&peer);
#if defined(CONFIG_BT_SETTINGS)
	err = bt_settings_delete_sc(BT_ID_DEFAULT, &peer);
#else
	err = -ENOTSUP;
#endif /* CONFIG_BT_SETTINGS */
	TEST_ASSERT(err == 0, "Deleting the saved range failed (err %d)", err);

	TEST_PASS_AND_EXIT("Server done");
}

/* Second boot with A, so the stored hash matches. The client is
 * change-unaware with no Service Changed entry: when it encrypts, the full
 * range is sent to it, and confirming it makes the client change-aware.
 */
void server_aware_missing(void)
{
	sc_register_service();
	setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	start_dispatch_count();

	/* The client encrypted and holds the full range */
	sc_advertise();
	bk_sync_wait();
	expect_no_dispatch();
	expect_unaware(get_g_conn());
	bk_sync_send();

	wait_aware(get_g_conn());
	bk_sync_send();
	sc_wait_disconnected();

	TEST_PASS_AND_EXIT("Server done");
}

/* As server_aware_missing, but the client holds the indication of B when it
 * encrypts the link. B covers the current database, but without a Service
 * Changed entry its confirmation cannot make the client change-aware, and it
 * does not cover A: the full range is still queued behind it.
 */
void server_aware_missing_pending(void)
{
	sc_register_service();
	setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	start_dispatch_count();

	sc_advertise();
	bk_sync_wait();
	register_svc_b();
	wait_dispatch(1, 1);

	/* The client holds B and encrypted */
	bk_sync_wait();
	expect_no_dispatch_since(1);
	expect_unaware(get_g_conn());
	bk_sync_send();

	wait_aware(get_g_conn());
	bk_sync_send();
	sc_wait_disconnected();

	TEST_PASS_AND_EXIT("Server done");
}

/* Second boot without A: the stored hash does not match, and the full range is
 * indicated. The client must stay change-unaware until it confirms that.
 */
static void server_aware_boot(bool with_a)
{
	if (with_a) {
		/* The same database as before the reboot */
		sc_register_service();
	}

	setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");

	/* The client holds the confirmation of the restored range */
	sc_advertise();
	bk_sync_wait();
	expect_unaware(get_g_conn());
	bk_sync_send();

	wait_aware(get_g_conn());
	bk_sync_send();
	sc_wait_disconnected();

	TEST_PASS_AND_EXIT("Server done");
}

void server_aware_boot_mismatch(void)
{
	server_aware_boot(false);
}

void server_aware_boot_match(void)
{
	server_aware_boot(true);
}

/* Second boot without A, connecting to the client at once: the saved range of A
 * is indicated at connection, and the full range is queued behind it on the
 * same connection. Confirming both must make the client change-aware.
 */
void server_aware_boot_fast(void)
{
	bt_addr_le_t peer;
	struct bt_conn *conn;
	int err;

	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");

	/* The client advertises to the server */
	bk_sync_wait();

	setup();
	sc_bonded_peer(&peer);
	err = bt_conn_le_create(&peer, BT_CONN_LE_CREATE_CONN, BT_LE_CONN_PARAM_DEFAULT, &conn);
	TEST_ASSERT(err == 0, "bt_conn_le_create failed (%d)", err);
	bt_conn_unref(conn);
	wait_connected();

	/* The client holds the confirmation of the saved range. The full range
	 * was dispatched to the connection, not saved for the peer.
	 */
	bk_sync_wait();
	wait_dispatch(1, 1);
	expect_unaware(get_g_conn());
	bk_sync_send();

	/* The client confirmed the saved range and holds the full range */
	bk_sync_wait();
	expect_unaware(get_g_conn());
	bk_sync_send();

	wait_aware(get_g_conn());
	bk_sync_send();
	sc_wait_disconnected();

	TEST_PASS_AND_EXIT("Server done");
}

/* As server_aware_boot_fast, but the client confirms the saved range of A
 * before the full range is sent: that confirmation alone must not make the
 * client change-aware, as A may not cover the changes made before the reboot
 */
void server_aware_boot_fast_early(void)
{
	bt_addr_le_t peer;
	struct bt_conn *conn;
	int err;

	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");

	/* The client advertises to the server */
	bk_sync_wait();

	/* Hold back the full range until the client has confirmed A */
	atomic_set(&sc_hold, 1);
	setup();
	start_dispatch_count();
	sc_bonded_peer(&peer);
	err = bt_conn_le_create(&peer, BT_CONN_LE_CREATE_CONN, BT_LE_CONN_PARAM_DEFAULT, &conn);
	TEST_ASSERT(err == 0, "bt_conn_le_create failed (%d)", err);
	bt_conn_unref(conn);
	wait_connected();

	/* The client confirmed the saved range, then read from the server */
	bk_sync_wait();
	TEST_ASSERT(atomic_get(&dispatch_count) == dispatch_base, "Full range already sent");
	expect_unaware(get_g_conn());

	atomic_set(&sc_hold, 0);
	bt_testing_gatt_sc_release();
	wait_dispatch(1, 1);
	bk_sync_send();

	/* The client holds the full range */
	bk_sync_wait();
	expect_unaware(get_g_conn());
	bk_sync_send();

	wait_aware(get_g_conn());
	bk_sync_send();
	sc_wait_disconnected();

	TEST_PASS_AND_EXIT("Server done");
}

#if defined(CONFIG_BT_EATT)
/* The indication of A is lost with the EATT bearer it was sent on, then the
 * client confirms B on the only bearer left
 */
void server_aware_eatt(void)
{
	setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	wait_bonded_client();

	/* The client connected an EATT bearer */
	bk_sync_wait();

	sc_register_service();
	wait_dispatch(1, 1);

	/* The client closed the bearer with the indication of A */
	bk_sync_wait();
	TEST_ASSERT(bt_att_fixed_chan_only(get_g_conn()), "EATT bearer still connected");
	expect_unaware(get_g_conn());

	register_svc_b();
	wait_dispatch(2, 1);
	bk_sync_wait();
	read_client();

	/* A is saved to be sent again, so B does not cover every change */
	expect_unaware(get_g_conn());
	sc_disconnect();

	/* The client holds the saved range indicated when it connects again,
	 * then confirms it
	 */
	sc_advertise();
	bk_sync_wait();
	expect_unaware(get_g_conn());
	bk_sync_send();
	wait_aware(get_g_conn());
	bk_sync_send();
	sc_wait_disconnected();

	TEST_PASS_AND_EXIT("Server done");
}
/* The client confirms A on its EATT bearer, which does not make it
 * change-aware, then disconnects without reading the database hash: it is
 * change-unaware with no range saved
 */
static void server_unaware_empty(void)
{
	setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	wait_bonded_client();

	/* The client connected an EATT bearer */
	bk_sync_wait();

	sc_register_service();
	wait_dispatch(1, 1);

	/* The client confirmed A on the EATT bearer */
	bk_sync_wait();
	expect_unaware(get_g_conn());
	sc_wait_disconnected();

	start_dispatch_count();
	sc_advertise();

	/* The client got nothing at connection */
	bk_sync_wait();
	expect_unaware(get_g_conn());
}

/* A change-unaware client with no range saved encrypts the link: the full
 * range is sent to it only, and confirming it makes the client change-aware
 */
void server_aware_encrypt(void)
{
	server_unaware_empty();
	bk_sync_send();

	/* The client encrypted and holds the full range */
	bk_sync_wait();
	expect_no_dispatch();
	expect_unaware(get_g_conn());
	bk_sync_send();

	wait_aware(get_g_conn());
	bk_sync_send();
	sc_wait_disconnected();

	TEST_PASS_AND_EXIT("Server done");
}

/* As server_aware_encrypt, but the full range cannot be sent: it is kept for
 * the next connection
 */
void server_aware_encrypt_fail(void)
{
	server_unaware_empty();

	/* Take all ATT requests, so the full range cannot be sent */
	sc_hold_requests(0U);
	bk_sync_send();

	/* The client encrypted */
	bk_sync_wait();
	expect_no_dispatch();
	sc_release_requests();
	expect_unaware(get_g_conn());
	bk_sync_send();
	sc_wait_disconnected();

	/* The client holds the full range indicated at connection */
	sc_advertise();
	bk_sync_wait();
	TEST_ASSERT(atomic_get(&dispatch_count) == dispatch_base, "Service Changed dispatched");
	expect_unaware(get_g_conn());
	bk_sync_send();

	wait_aware(get_g_conn());
	bk_sync_send();
	sc_wait_disconnected();

	TEST_PASS_AND_EXIT("Server done");
}
/* As server_aware_encrypt, but the client disconnects without confirming the
 * full range: it is kept for the next connection
 */
void server_aware_encrypt_unconfirmed(void)
{
	server_unaware_empty();
	bk_sync_send();

	/* The client encrypted and holds the full range */
	bk_sync_wait();
	expect_no_dispatch();
	bk_sync_send();
	sc_wait_disconnected();

	/* The client holds the full range indicated at connection */
	sc_advertise();
	bk_sync_wait();
	TEST_ASSERT(atomic_get(&dispatch_count) == dispatch_base, "Service Changed dispatched");
	expect_unaware(get_g_conn());
	bk_sync_send();

	wait_aware(get_g_conn());
	bk_sync_send();
	sc_wait_disconnected();

	TEST_PASS_AND_EXIT("Server done");
}
#endif /* CONFIG_BT_EATT */

/* Client */

/* A client that uses robust caching subscribes and bonds */
static void bond(void)
{
	sc_connect();
	sc_enable_robust_caching();
	(void)sc_subscribe();
	sc_bond();
}

/* Hold back the confirmation of the next indication */
static void hold_next_confirm(void)
{
	UNSET_FLAG(flag_held);
	atomic_set(&hold_next, 1);
}

static void send_held_confirm(void)
{
	int err;

	err = bt_testing_att_send_held_confirm();
	TEST_ASSERT(err == 0, "Sending the held confirmation failed (err %d)", err);
}

/* Wait for the confirmation of an indication to be held back */
static void wait_held(void)
{
	WAIT_FOR_FLAG_TIMEOUT(flag_held, K_SECONDS(5));
	TEST_ASSERT(IS_FLAG_SET(flag_held), "No Service Changed indication");
}

static void encrypt(void)
{
	set_security(BT_SECURITY_L2);

	while (bt_conn_get_security(get_g_conn()) < BT_SECURITY_L2) {
		k_sleep(K_MSEC(1));
	}
}

/* Confirm the held full range, then check that the server sees the client
 * change-aware
 */
static void confirm_full(atomic_val_t count)
{
	wait_held();
	sc_expect(count, BT_ATT_FIRST_ATTRIBUTE_HANDLE, BT_ATT_LAST_ATTRIBUTE_HANDLE);
	bk_sync_send();

	/* The server saw the client still change-unaware */
	bk_sync_wait();
	send_held_confirm();

	/* The server saw the client become change-aware */
	bk_sync_wait();
	sc_read_name(get_g_conn());
	sc_expect_read(BT_ATT_ERR_SUCCESS);

	TEST_PASS("Client done");
	sc_disconnect();
}

/* Connect again: the server must still see the client as change-unaware */
static void reconnect_unaware(void)
{
	k_sleep(K_MSEC(500));
	read_on_connect = true;
	sc_connect();
	sc_expect_read(BT_ATT_ERR_DB_OUT_OF_SYNC);
	read_on_connect = false;

	TEST_PASS("Client done");
	disconnect();
}

void client_aware_live(void)
{
	setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	bond();

	hold_next_confirm();
	WAIT_FOR_FLAG(flag_held);
	sc_expect(1, SC_NEW_SVC_HANDLE, SC_NEW_SVC_HANDLE);
	bk_sync_send();

	/* The server registers B */
	bk_sync_wait();
	hold_next_confirm();
	send_held_confirm();

	WAIT_FOR_FLAG(flag_held);
	sc_expect(2, SVC_B_HANDLE, SVC_B_HANDLE);
	bk_sync_send();
	sc_wait_disconnected();

	reconnect_unaware();
}

void client_aware_fail(void)
{
	setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	bond();

	sc_wait_count(1);
	sc_expect(1, SVC_B_HANDLE, SVC_B_HANDLE);
	bk_sync_send();
	sc_wait_disconnected();

	reconnect_unaware();
}

void client_aware_restore(void)
{
	setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	bond();
	sc_disconnect();

	/* Let the server register A and save its range */
	k_sleep(K_SECONDS(2));

	hold_next_confirm();
	sc_connect();
	WAIT_FOR_FLAG(flag_held);
	sc_expect(1, SC_NEW_SVC_HANDLE, SC_NEW_SVC_HANDLE);
	bk_sync_send();

	/* The server registered B, which could not be sent */
	bk_sync_wait();
	send_held_confirm();
	bk_sync_send();
	sc_wait_disconnected();

	reconnect_unaware();
}

/* Holds the confirmation of A until B is queued, then holds B */
void client_aware_two_hold(void)
{
	setup_two();
	bond();

	hold_next_confirm();
	bc_send(0);
	WAIT_FOR_FLAG(flag_held);
	sc_expect(1, SC_NEW_SVC_HANDLE, SC_NEW_SVC_HANDLE);
	bc_send(0);

	/* The server queued B */
	bc_wait(0);
	hold_next_confirm();
	send_held_confirm();
	WAIT_FOR_FLAG(flag_held);
	sc_expect(2, SVC_B_HANDLE, SVC_B_HANDLE);
	bc_send(0);

	bc_wait(0);
	send_held_confirm();

	/* The server saw this client become change-aware */
	bc_wait(0);
	TEST_PASS("Client done");
	disconnect();
}

/* Confirms every indication at once, without bonding */
void client_aware_two_fast(void)
{
	setup_two();

	/* The other client is connected */
	bc_wait(0);
	sc_connect();
	sc_enable_robust_caching();
	(void)sc_subscribe();
	bc_send(0);

	sc_wait_count(2);
	sc_expect_range(0, SC_NEW_SVC_HANDLE, SC_NEW_SVC_HANDLE);
	sc_expect_range(1, SVC_B_HANDLE, SVC_B_HANDLE);

	/* The server saw client 1 become change-aware */
	bc_wait(0);
	TEST_PASS("Client done");
	disconnect();
}

void client_aware_boot_1(void)
{
	setup();
	bond();
	sc_disconnect();

	TEST_PASS("Client done");
}

/* Nothing is indicated at connection, then the full range when encrypting */
void client_aware_missing(void)
{
	setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	sc_resubscribe();

	sc_connect();
	k_sleep(K_MSEC(500));
	sc_expect(0, 0U, 0U);

	hold_next_confirm();
	encrypt();
	confirm_full(1);
}

/* The client bonds, then connects again without encrypting the link. With
 * hold, the confirmation of the next indication is held back.
 */
static void client_reconnect_unencrypted(bool hold)
{
	setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	bond();
	sc_disconnect();

	k_sleep(K_MSEC(500));
	sc_connect();

	if (hold) {
		hold_next_confirm();
	}

	bk_sync_send();
}

void client_aware_encrypt_pending(void)
{
	client_reconnect_unencrypted(true);
	wait_held();
	sc_expect(1, SC_NEW_SVC_HANDLE, SC_NEW_SVC_HANDLE);
	encrypt();
	bk_sync_send();

	/* The server saw the client still change-unaware */
	bk_sync_wait();
	send_held_confirm();

	/* The server saw the client become change-aware. Nothing was queued
	 * behind A.
	 */
	bk_sync_wait();
	sc_read_name(get_g_conn());
	sc_expect_read(BT_ATT_ERR_SUCCESS);
	k_sleep(K_MSEC(500));
	sc_expect(1, SC_NEW_SVC_HANDLE, SC_NEW_SVC_HANDLE);

	TEST_PASS("Client done");
	sc_disconnect();
}

void client_aware_encrypt_held(void)
{
	client_reconnect_unencrypted(false);

	/* The server registered A and holds it back */
	bk_sync_wait();
	hold_next_confirm();
	encrypt();
	confirm_full(1);
}

void client_aware_encrypt_reserved(void)
{
	setup();
	sc_connect();
	sc_enable_robust_caching();
	(void)sc_subscribe_value(BIT(2));
	sc_bond();
	sc_disconnect();

	/* The server changes the database meanwhile */
	k_sleep(K_SECONDS(1));
	sc_connect();
	encrypt();
	k_sleep(K_SECONDS(1));
	sc_expect(0, 0U, 0U);

	TEST_PASS("Client done");
	sc_disconnect();
}

void client_aware_missing_pending(void)
{
	setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	sc_resubscribe();

	sc_connect();
	hold_next_confirm();
	bk_sync_send();

	wait_held();
	sc_expect(1, SVC_B_HANDLE, SVC_B_HANDLE);
	encrypt();
	bk_sync_send();

	/* The server saw the client still change-unaware */
	bk_sync_wait();
	send_held_confirm();

	/* The server saw the client become change-aware, after the full range */
	bk_sync_wait();
	sc_expect(2, BT_ATT_FIRST_ATTRIBUTE_HANDLE, BT_ATT_LAST_ATTRIBUTE_HANDLE);
	sc_read_name(get_g_conn());
	sc_expect_read(BT_ATT_ERR_SUCCESS);

	TEST_PASS("Client done");
	sc_disconnect();
}

/* Hold the confirmation of the range restored at connection */
static void client_aware_boot(uint16_t start, uint16_t end)
{
	setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	sc_resubscribe();

	hold_next_confirm();
	sc_connect();
	WAIT_FOR_FLAG(flag_held);
	sc_expect(1, start, end);
	bk_sync_send();

	/* The server saw the client change-unaware */
	bk_sync_wait();
	send_held_confirm();

	/* The server saw the client become change-aware */
	bk_sync_wait();
	sc_read_name(get_g_conn());
	sc_expect_read(BT_ATT_ERR_SUCCESS);
	sc_expect(1, start, end);

	TEST_PASS("Client done");
	disconnect();
}

void client_aware_boot_fast(void)
{
	bt_addr_le_t peer;
	int err;

	setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	sc_resubscribe();
	sc_bonded_peer(&peer);

	/* High duty cycle directed advertising, so that the server connects
	 * before the full range is dispatched
	 */
	hold_next_confirm();
	err = bt_le_adv_start(BT_LE_ADV_CONN_DIR(&peer), NULL, 0, NULL, 0);
	TEST_ASSERT(err == 0, "bt_le_adv_start failed (%d)", err);
	bk_sync_send();
	wait_connected();

	WAIT_FOR_FLAG(flag_held);
	sc_expect(1, SC_NEW_SVC_HANDLE, SC_NEW_SVC_HANDLE);
	bk_sync_send();

	/* The server saw the full range queued and the client change-unaware.
	 * The server sends the full range once it has handled this confirmation.
	 */
	bk_sync_wait();
	hold_next_confirm();
	send_held_confirm();
	WAIT_FOR_FLAG(flag_held);
	sc_expect(2, BT_ATT_FIRST_ATTRIBUTE_HANDLE, BT_ATT_LAST_ATTRIBUTE_HANDLE);
	bk_sync_send();

	/* The server saw the client still change-unaware */
	bk_sync_wait();
	send_held_confirm();

	/* The server saw the client become change-aware */
	bk_sync_wait();
	sc_read_name(get_g_conn());
	sc_expect_read(BT_ATT_ERR_SUCCESS);
	sc_expect(2, BT_ATT_FIRST_ATTRIBUTE_HANDLE, BT_ATT_LAST_ATTRIBUTE_HANDLE);

	TEST_PASS("Client done");
	disconnect();
}

void client_aware_boot_fast_early(void)
{
	bt_addr_le_t peer;
	int err;

	setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	sc_resubscribe();
	sc_bonded_peer(&peer);

	hold_next_confirm();
	err = bt_le_adv_start(BT_LE_ADV_CONN_DIR(&peer), NULL, 0, NULL, 0);
	TEST_ASSERT(err == 0, "bt_le_adv_start failed (%d)", err);
	bk_sync_send();
	wait_connected();

	WAIT_FOR_FLAG(flag_held);
	sc_expect(1, SC_NEW_SVC_HANDLE, SC_NEW_SVC_HANDLE);

	/* ATT handles the PDUs of a bearer in order: once the read is answered,
	 * the server has handled the confirmation. The client must still be
	 * change-unaware.
	 */
	send_held_confirm();
	sc_read_name(get_g_conn());
	sc_expect_read(BT_ATT_ERR_DB_OUT_OF_SYNC);
	hold_next_confirm();
	bk_sync_send();

	/* The server sent the full range */
	WAIT_FOR_FLAG(flag_held);
	sc_expect(2, BT_ATT_FIRST_ATTRIBUTE_HANDLE, BT_ATT_LAST_ATTRIBUTE_HANDLE);
	bk_sync_wait();
	bk_sync_send();

	/* The server saw the client still change-unaware */
	bk_sync_wait();
	send_held_confirm();

	/* The server saw the client become change-aware */
	bk_sync_wait();
	sc_read_name(get_g_conn());
	sc_expect_read(BT_ATT_ERR_SUCCESS);
	sc_expect(2, BT_ATT_FIRST_ATTRIBUTE_HANDLE, BT_ATT_LAST_ATTRIBUTE_HANDLE);

	TEST_PASS("Client done");
	disconnect();
}

void client_aware_boot_mismatch(void)
{
	client_aware_boot(BT_ATT_FIRST_ATTRIBUTE_HANDLE, BT_ATT_LAST_ATTRIBUTE_HANDLE);
}

void client_aware_boot_match(void)
{
	client_aware_boot(SC_NEW_SVC_HANDLE, SC_NEW_SVC_HANDLE);
}

/* Check that the client got A, B and C, in this order */
static void expect_abc(void)
{
	sc_wait_count(3);
	sc_expect_range(0, SC_NEW_SVC_HANDLE, SC_NEW_SVC_HANDLE);
	sc_expect_range(1, SVC_B_HANDLE, SVC_B_HANDLE);
	sc_expect_range(2, SVC_C_HANDLE, SVC_C_HANDLE);
}

/* Holds A until told, then holds B until told */
void client_aware_stale_1(void)
{
	setup_two();
	sc_connect();
	(void)sc_subscribe();

	hold_next_confirm();
	bc_send(0);
	WAIT_FOR_FLAG(flag_held);
	sc_expect(1, SC_NEW_SVC_HANDLE, SC_NEW_SVC_HANDLE);
	bc_send(0);

	/* Confirm A, hold B */
	bc_wait(0);
	hold_next_confirm();
	send_held_confirm();
	WAIT_FOR_FLAG(flag_held);
	sc_expect(2, SVC_B_HANDLE, SVC_B_HANDLE);
	bc_send(0);

	/* Confirm B, and C at once */
	bc_wait(0);
	send_held_confirm();
	expect_abc();
	bc_send(0);

	bc_wait(0);
	TEST_PASS("Client done");
	disconnect();
}

/* Confirms A at once, then holds B until told */
void client_aware_stale_2(void)
{
	setup_two();

	/* The other client is connected */
	bc_wait(0);
	sc_connect();
	(void)sc_subscribe();
	bc_send(0);

	sc_wait_count(1);
	sc_expect(1, SC_NEW_SVC_HANDLE, SC_NEW_SVC_HANDLE);
	hold_next_confirm();
	bc_send(0);

	WAIT_FOR_FLAG(flag_held);
	sc_expect(2, SVC_B_HANDLE, SVC_B_HANDLE);
	bc_send(0);

	/* Confirm B, and C at once */
	bc_wait(0);
	send_held_confirm();
	expect_abc();
	bc_send(0);

	bc_wait(0);
	TEST_PASS("Client done");
	disconnect();
}

#if defined(CONFIG_BT_EATT)
void client_aware_eatt(void)
{
	int err;

	setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	bond();

	err = bt_eatt_connect(get_g_conn(), 1);
	TEST_ASSERT(err == 0, "Connecting EATT failed (err %d)", err);

	while (bt_eatt_count(get_g_conn()) < 1U) {
		k_sleep(K_MSEC(10));
	}

	/* The server sends on the newest bearer first */
	hold_next_confirm();
	bk_sync_send();
	WAIT_FOR_FLAG(flag_held);
	sc_expect(1, SC_NEW_SVC_HANDLE, SC_NEW_SVC_HANDLE);

	err = bt_eatt_disconnect_one(get_g_conn());
	TEST_ASSERT(err == 0, "Disconnecting EATT failed (err %d)", err);

	while (bt_eatt_count(get_g_conn()) > 0U) {
		k_sleep(K_MSEC(10));
	}

	/* The held confirmation is dropped with its bearer */
	send_held_confirm();
	bk_sync_send();

	sc_wait_count(2);
	sc_expect(2, SVC_B_HANDLE, SVC_B_HANDLE);
	bk_sync_send();
	sc_wait_disconnected();

	/* The whole database is indicated again, as A was not confirmed */
	k_sleep(K_MSEC(500));
	hold_next_confirm();
	sc_connect();
	WAIT_FOR_FLAG(flag_held);
	sc_expect(3, BT_ATT_FIRST_ATTRIBUTE_HANDLE, BT_ATT_LAST_ATTRIBUTE_HANDLE);
	bk_sync_send();

	/* The server saw the client still change-unaware */
	bk_sync_wait();
	send_held_confirm();

	/* The server saw the client become change-aware */
	bk_sync_wait();
	sc_read_name(get_g_conn());
	sc_expect_read(BT_ATT_ERR_SUCCESS);

	TEST_PASS("Client done");
	sc_disconnect();
}
/* See server_unaware_empty() */
static void client_unaware_empty(void)
{
	int err;

	setup();
	TEST_ASSERT(bk_sync_init() == 0, "Failed to open backchannel");
	bond();

	err = bt_eatt_connect(get_g_conn(), 1);
	TEST_ASSERT(err == 0, "Connecting EATT failed (err %d)", err);

	while (bt_eatt_count(get_g_conn()) < 1U) {
		k_sleep(K_MSEC(10));
	}

	bk_sync_send();

	/* The server sends on the newest bearer first */
	sc_wait_count(1);
	sc_expect(1, SC_NEW_SVC_HANDLE, SC_NEW_SVC_HANDLE);
	k_sleep(K_MSEC(100));
	bk_sync_send();
	sc_disconnect();

	/* Connect again on the fixed bearer only, without encryption */
	k_sleep(K_MSEC(500));
	sc_connect();
	k_sleep(K_MSEC(500));
	sc_expect(1, SC_NEW_SVC_HANDLE, SC_NEW_SVC_HANDLE);
	bk_sync_send();
}

void client_aware_encrypt(void)
{
	client_unaware_empty();

	bk_sync_wait();
	hold_next_confirm();
	encrypt();
	confirm_full(2);
}

void client_aware_encrypt_fail(void)
{
	client_unaware_empty();

	/* The server took its ATT requests */
	bk_sync_wait();
	encrypt();
	bk_sync_send();

	bk_sync_wait();
	sc_expect(1, SC_NEW_SVC_HANDLE, SC_NEW_SVC_HANDLE);
	sc_disconnect();

	/* The range kept for the client is indicated at connection */
	k_sleep(K_MSEC(500));
	hold_next_confirm();
	sc_connect();
	confirm_full(2);
}
void client_aware_encrypt_unconfirmed(void)
{
	client_unaware_empty();

	bk_sync_wait();
	hold_next_confirm();
	encrypt();
	wait_held();
	sc_expect(2, BT_ATT_FIRST_ATTRIBUTE_HANDLE, BT_ATT_LAST_ATTRIBUTE_HANDLE);
	bk_sync_send();

	/* Disconnect without confirming it */
	bk_sync_wait();
	sc_disconnect();

	k_sleep(K_MSEC(500));
	hold_next_confirm();
	sc_connect();
	confirm_full(3);
}
#endif /* CONFIG_BT_EATT */
