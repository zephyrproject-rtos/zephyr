/*
 * Copyright (c) 2017-2021 Nordic Semiconductor ASA
 * Copyright (c) 2015-2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/sys/byteorder.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/buf.h>

#include <common/bt_str.h>

#include <host/hci_core.h>
#include <host/conn_internal.h>
#include <host/keys.h>
#include "br.h"
#include "sco_internal.h"

#define LOG_LEVEL CONFIG_BT_HCI_CORE_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(bt_br);

#define RSSI_INVALID 127

enum __packed resolve_name_state {
	RESOLVE_REMOTE_NAME_PENDING,
	RESOLVE_REMOTE_NAME_RESOLVING,
	RESOLVE_REMOTE_NAME_RESOLVED,
};

struct bt_br_discovery_result *discovery_results;
static size_t discovery_results_size;
static size_t discovery_results_count;
/* Inquiry Complete has been received, names are being resolved */
static bool discovery_inquiry_complete;
/* The Inquiry Complete of the last stopped discovery was already handled */
static bool discovery_inquiry_complete_dropped;
/* Counts the starts, so that an event handler can tell a restart */
static uint32_t discovery_starts;
/* Generation of the active discovery, or 0 when none is active. Read by the
 * HCI RX path when an event enters the RX queue, without discovery_lock.
 */
static atomic_t discovery_rx_gen;
/* Protects the discovery state shared with the event handlers. It is never
 * held across a discovery callback or an HCI command.
 */
static K_MUTEX_DEFINE(discovery_lock);
/* Serializes bt_br_discovery_start() and bt_br_discovery_stop() */
static K_MUTEX_DEFINE(discovery_mutex);
static sys_slist_t discovery_cbs = SYS_SLIST_STATIC_INIT(&discovery_cbs);

#if defined(CONFIG_BT_TESTING)
static void (*discovery_test_before_name_request)(void);

void bt_br_discovery_test_before_name_request_set(void (*cb)(void))
{
	discovery_test_before_name_request = cb;
}
#endif

static bt_br_conn_req_func_t br_conn_req_func;

/* SCO and eSCO requests have a reject command of their own (Core Vol 4, Part E, 7.7.4) */
static void reject_sync_conn(const bt_addr_t *bdaddr, uint8_t reason)
{
	struct bt_hci_cp_reject_sync_conn_req *cp;
	struct net_buf *buf;
	int err;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		LOG_WRN("No buffer to reject sync conn from %s", bt_addr_str(bdaddr));
		return;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	bt_addr_copy(&cp->bdaddr, bdaddr);
	cp->reason = reason;

	err = bt_hci_cmd_send_sync(BT_HCI_OP_REJECT_SYNC_CONN_REQ, buf, NULL);
	if (err != 0) {
		LOG_WRN("Failed to reject sync conn from %s (err %d)", bt_addr_str(bdaddr), err);
	}
}

static int reject_conn(const bt_addr_t *bdaddr, uint8_t reason)
{
	struct bt_hci_cp_reject_conn_req *cp;
	struct net_buf *buf;
	int err;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	bt_addr_copy(&cp->bdaddr, bdaddr);
	cp->reason = reason;

	err = bt_hci_cmd_send_sync(BT_HCI_OP_REJECT_CONN_REQ, net_buf_take_plain(&buf), NULL);
	if (err) {
		return err;
	}

	return 0;
}

static uint8_t accept_conn(const struct bt_hci_evt_conn_request *evt)
{
	struct bt_hci_cp_accept_conn_req *cp;
	struct net_buf *buf;
	uint32_t cod;
	int err;
	enum bt_br_conn_req_rsp rsp;
	uint8_t role;

	if (br_conn_req_func != NULL) {
		cod = sys_get_le24(evt->dev_class);
		rsp = br_conn_req_func(&evt->bdaddr, cod);

		switch (rsp) {
		case BT_BR_CONN_REQ_ACCEPT_CENTRAL:
		case BT_BR_CONN_REQ_ACCEPT_PERIPHERAL:
			role = (uint8_t)rsp;
			break;
		case BT_BR_CONN_REQ_REJECT_NO_RESOURCES:
		case BT_BR_CONN_REQ_REJECT_SECURITY:
		case BT_BR_CONN_REQ_REJECT_ADDR:
			return (uint8_t)rsp;
		default:
			return BT_HCI_ERR_UNSPECIFIED;
		}
	} else {
		role = IS_ENABLED(CONFIG_BT_ACCEPT_CONN_AS_CENTRAL) ?
			BT_HCI_ROLE_CENTRAL : BT_HCI_ROLE_PERIPHERAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return BT_HCI_ERR_INSUFFICIENT_RESOURCES;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	bt_addr_copy(&cp->bdaddr, &evt->bdaddr);
	cp->role = role;

	err = bt_hci_cmd_send_sync(BT_HCI_OP_ACCEPT_CONN_REQ, net_buf_take_plain(&buf), NULL);
	if (err != 0) {
		return BT_HCI_ERR_UNSPECIFIED;
	}

	return BT_HCI_ERR_SUCCESS;
}

void bt_hci_conn_req(struct net_buf *buf)
{
	struct bt_hci_evt_conn_request *evt = (void *)buf->data;
	struct bt_conn *conn;
	uint8_t err;

	LOG_DBG("conn req from %s, type 0x%02x", bt_addr_str(&evt->bdaddr), evt->link_type);

	if (evt->link_type != BT_HCI_ACL) {
		err = bt_esco_conn_req(evt);
		if (err != BT_HCI_ERR_SUCCESS) {
			reject_sync_conn(&evt->bdaddr, err);
		}
		return;
	}

	conn = bt_conn_add_br(&evt->bdaddr);
	if (conn == NULL) {
		reject_conn(&evt->bdaddr, BT_HCI_ERR_INSUFFICIENT_RESOURCES);
		return;
	}

	/* The role is peripheral by default. If CONFIG_BT_ACCEPT_CONN_AS_CENTRAL is enabled,
	 * the role will be updated by the role change event if the role switch is accepted by
	 * the peer device.
	 */
	conn->role = BT_CONN_ROLE_PERIPHERAL;
	/* From here on the address lookup finds the connection */
	bt_conn_set_state(conn, BT_CONN_INITIATING);

	err = accept_conn(evt);
	if (err != BT_HCI_ERR_SUCCESS) {
		LOG_ERR("Failed to accept conn from %s (err %u)", bt_addr_str(&evt->bdaddr), err);
		reject_conn(&evt->bdaddr, err);
		bt_conn_set_state(conn, BT_CONN_DISCONNECTED);
	}

	bt_conn_unref(conn);
}

static bool br_sufficient_key_size(struct bt_conn *conn)
{
	struct bt_hci_cp_read_encryption_key_size *cp;
	struct bt_hci_rp_read_encryption_key_size *rp;
	struct net_buf *buf, *rsp;
	uint8_t key_size;
	int err;

	if (!bt_dev_cmd_supported(BT_DEV_CMD_READ_ENC_KEY_SIZE)) {
		if (!IS_ENABLED(CONFIG_BT_BR_ALLOW_UNKNOWN_ENC_KEY_SIZE)) {
			LOG_WRN("Controller cannot report the encryption key size");
			return false;
		}

		/* The key size stays 0, as unknown */
		LOG_DBG("Encryption key size unknown");
		return conn->sec_level < BT_SECURITY_L4;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		LOG_ERR("Failed to allocate command buffer");
		return false;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);

	err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_ENCRYPTION_KEY_SIZE, net_buf_take_plain(&buf),
				   &rsp);
	if (err) {
		LOG_ERR("Failed to read encryption key size (err %d)", err);
		return false;
	}

	if (rsp->len < sizeof(*rp)) {
		LOG_ERR("Too small command complete for encryption key size");
		net_buf_unref(rsp);
		return false;
	}

	rp = (void *)rsp->data;
	key_size = rp->key_size;
	net_buf_unref(rsp);

	if (conn->br.link_key) {
		conn->br.link_key->enc_key_size = key_size;
	}

	LOG_DBG("Encryption key size is %u", key_size);

	if (conn->sec_level == BT_SECURITY_L4) {
		return key_size == BT_HCI_ENCRYPTION_KEY_SIZE_MAX;
	}

	return key_size >= CONFIG_BT_BR_MIN_ENC_KEY_SIZE;
}

static bool br_sec_level_update(struct bt_conn *conn)
{
	if (!conn->encrypt) {
		conn->sec_level = BT_SECURITY_L1;
		return true;
	}

	if (conn->br.link_key) {
		if (conn->br.link_key->flags & BT_LINK_KEY_AUTHENTICATED) {
			if (conn->encrypt == BT_HCI_ENCRYPTION_ON_BR_AES_CCM) {
				conn->sec_level = BT_SECURITY_L4;
			} else {
				conn->sec_level = BT_SECURITY_L3;
			}
		} else {
			conn->sec_level = BT_SECURITY_L2;
		}
	} else {
		LOG_WRN("No BR/EDR link key found");
		conn->sec_level = BT_SECURITY_L2;
	}

	if (!br_sufficient_key_size(conn)) {
		LOG_ERR("Encryption key size is not sufficient");
		return false;
	}

	if (conn->required_sec_level > conn->sec_level) {
		LOG_ERR("Failed to set required security level");
		return false;
	}

	return true;
}

bool bt_br_update_sec_level(struct bt_conn *conn)
{
	if (!br_sec_level_update(conn)) {
		bt_conn_disconnect(conn, BT_HCI_ERR_AUTH_FAIL);
		return false;
	}

	return true;
}

void bt_hci_synchronous_conn_complete(struct net_buf *buf)
{
	struct bt_hci_evt_sync_conn_complete *evt = (void *)buf->data;
	struct bt_conn *sco_conn;
	uint16_t handle = sys_le16_to_cpu(evt->handle);

	LOG_DBG("status 0x%02x, handle %u, type 0x%02x", evt->status, handle, evt->link_type);

	sco_conn = bt_conn_lookup_addr_sco(&evt->bdaddr);
	if (!sco_conn) {
		LOG_ERR("Unable to find conn for %s", bt_addr_str(&evt->bdaddr));
		return;
	}

	if (evt->status) {
		sco_conn->err = evt->status;
		bt_conn_set_state(sco_conn, BT_CONN_DISCONNECTED);
		bt_conn_unref(sco_conn);
		return;
	}

	sco_conn->handle = handle;
	sco_conn->sco.air_mode = evt->air_mode;
	sco_conn->sco.interval = evt->tx_interval;

	if (sco_conn->sco.link_type != evt->link_type) {
		LOG_WRN("link type mismatch %u != %u", sco_conn->sco.link_type, evt->link_type);
		sco_conn->sco.link_type = evt->link_type;
	}
	bt_conn_set_state(sco_conn, BT_CONN_CONNECTED);
	bt_conn_unref(sco_conn);
}

void bt_hci_conn_complete(struct net_buf *buf)
{
	struct bt_hci_evt_conn_complete *evt = (void *)buf->data;
	struct bt_conn *conn;
	struct bt_hci_cp_read_remote_features *cp;
	uint16_t handle = sys_le16_to_cpu(evt->handle);

	LOG_DBG("status 0x%02x, handle %u, type 0x%02x", evt->status, handle, evt->link_type);

	conn = bt_conn_lookup_addr_br(&evt->bdaddr);
	if (!conn) {
		LOG_ERR("Unable to find conn for %s", bt_addr_str(&evt->bdaddr));
		return;
	}

	if (evt->status) {
		conn->err = evt->status;
		bt_conn_set_state(conn, BT_CONN_DISCONNECTED);
		bt_conn_unref(conn);
		return;
	}

	conn->handle = handle;
	conn->err = 0U;
	conn->encrypt = evt->encr_enabled;

	if (!br_sec_level_update(conn)) {
		bt_conn_br_refuse(conn, BT_HCI_ERR_AUTH_FAIL);
		bt_conn_unref(conn);
		return;
	}

	bt_conn_set_state(conn, BT_CONN_CONNECTED);

	atomic_set_bit_to(conn->flags, BT_CONN_BR_BONDABLE, bt_get_bondable());

	bt_conn_connected(conn);

	bt_conn_unref(conn);

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = evt->handle;

	bt_hci_cmd_send_sync(BT_HCI_OP_READ_REMOTE_FEATURES, net_buf_take_plain(&buf), NULL);
}

static int request_name(const bt_addr_t *addr, uint8_t pscan, uint16_t offset)
{
	struct bt_hci_cp_remote_name_request *cp;
	struct net_buf *buf;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));

	bt_addr_copy(&cp->bdaddr, addr);
	cp->pscan_rep_mode = pscan;
	cp->reserved = 0x00; /* reserved, should be set to 0x00 */
	cp->clock_offset = offset;

	return bt_hci_cmd_send_sync(BT_HCI_OP_REMOTE_NAME_REQUEST, net_buf_take_plain(&buf), NULL);
}

#define EIR_SHORT_NAME    0x08
#define EIR_COMPLETE_NAME 0x09

static bool eir_has_name(const uint8_t *eir)
{
	int len = 240;

	while (len) {
		if (len < 2) {
			break;
		}

		/* Look for early termination */
		if (!eir[0]) {
			break;
		}

		/* Check if field length is correct */
		if (eir[0] > len - 1) {
			break;
		}

		switch (eir[1]) {
		case EIR_SHORT_NAME:
		case EIR_COMPLETE_NAME:
			if (eir[0] > 1) {
				return true;
			}
			break;
		default:
			break;
		}

		/* Parse next AD Structure */
		len -= eir[0] + 1;
		eir += eir[0] + 1;
	}

	return false;
}

static void discovery_reset_locked(void)
{
	discovery_results = NULL;
	discovery_results_size = 0;
	discovery_results_count = 0;
	discovery_inquiry_complete = false;
	discovery_inquiry_complete_dropped = false;
	(void)atomic_set(&discovery_rx_gen, 0);
}

void bt_br_discovery_reset(void)
{
	(void)k_mutex_lock(&discovery_lock, K_FOREVER);

	discovery_reset_locked();
	(void)k_mutex_unlock(&discovery_lock);
}

void bt_br_discovery_rx_tag(struct net_buf *buf)
{
	const struct bt_hci_evt_hdr *hdr;
	uint32_t starts;

	if (buf->len < sizeof(uint8_t) + sizeof(*hdr) || buf->data[0] != BT_HCI_H4_EVT) {
		return;
	}

	hdr = (const void *)(buf->data + sizeof(uint8_t));
	switch (hdr->evt) {
	case BT_HCI_EVT_INQUIRY_RESULT_WITH_RSSI:
	case BT_HCI_EVT_EXTENDED_INQUIRY_RESULT:
	case BT_HCI_EVT_INQUIRY_COMPLETE:
	case BT_HCI_EVT_REMOTE_NAME_REQ_COMPLETE:
		break;
	default:
		return;
	}

	starts = (uint32_t)atomic_get(&discovery_rx_gen);
	(void)memcpy(net_buf_user_data(buf), &starts, sizeof(starts));
}

static uint32_t discovery_rx_starts(const struct net_buf *buf)
{
	uint32_t starts;

	(void)memcpy(&starts, net_buf_user_data(buf), sizeof(starts));

	return starts;
}

static bool discovery_rx_current_locked(const struct net_buf *buf)
{
	uint32_t starts = discovery_rx_starts(buf);

	return atomic_test_bit(bt_dev.flags, BT_DEV_INQUIRY) && starts != 0U &&
	       starts == discovery_starts;
}

static bool discovery_recv_current(uint32_t starts)
{
	bool keep_going;

	(void)k_mutex_lock(&discovery_lock, K_FOREVER);
	keep_going = atomic_test_bit(bt_dev.flags, BT_DEV_INQUIRY) && discovery_starts == starts;
	(void)k_mutex_unlock(&discovery_lock);

	return keep_going;
}

/* Return false if a listener has stopped or restarted discovery */
static bool discovery_recv(const struct bt_br_discovery_result *result, uint32_t starts)
{
	struct bt_br_discovery_cb *listener, *next;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&discovery_cbs, listener, next, node) {
		if (listener->recv == NULL) {
			continue;
		}

		if (!discovery_recv_current(starts)) {
			return false;
		}

		listener->recv(result);

		if (!discovery_recv_current(starts)) {
			return false;
		}
	}

	return true;
}

static int remote_name_cancel(const bt_addr_t *addr)
{
	struct bt_hci_cp_remote_name_cancel *cp;
	struct net_buf *buf;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	bt_addr_copy(&cp->bdaddr, addr);

	return bt_hci_cmd_send_sync(BT_HCI_OP_REMOTE_NAME_CANCEL, net_buf_take_plain(&buf), NULL);
}

static bool check_request_name(uint32_t starts)
{
	for (;;) {
		struct bt_br_discovery_result *result = NULL;
		bt_addr_t addr;
		uint8_t pscan_rep_mode = 0U;
		uint16_t clock_offset = 0U;
		size_t i;
		int err;

		(void)k_mutex_lock(&discovery_lock, K_FOREVER);
		if (!atomic_test_bit(bt_dev.flags, BT_DEV_INQUIRY) || discovery_starts != starts) {
			(void)k_mutex_unlock(&discovery_lock);
			return false;
		}

		for (i = 0; i < discovery_results_count; i++) {
			struct bt_br_discovery_priv *priv = &discovery_results[i]._priv;

			if (eir_has_name(discovery_results[i].eir)) {
				continue;
			}

			if (priv->resolve_state != RESOLVE_REMOTE_NAME_PENDING) {
				continue;
			}

			result = &discovery_results[i];
			bt_addr_copy(&addr, &result->addr);
			pscan_rep_mode = priv->pscan_rep_mode;
			clock_offset = priv->clock_offset;
			priv->resolve_state = RESOLVE_REMOTE_NAME_RESOLVING;
			break;
		}

		if (result == NULL) {
			(void)k_mutex_unlock(&discovery_lock);
			return false;
		}

		(void)k_mutex_unlock(&discovery_lock);

#if defined(CONFIG_BT_TESTING)
		if (discovery_test_before_name_request != NULL) {
			discovery_test_before_name_request();
		}
#endif

		err = request_name(&addr, pscan_rep_mode, clock_offset);
		if (err == 0) {
			bool current;

			(void)k_mutex_lock(&discovery_lock, K_FOREVER);
			current = atomic_test_bit(bt_dev.flags, BT_DEV_INQUIRY) &&
				  discovery_starts == starts;
			(void)k_mutex_unlock(&discovery_lock);

			if (!current) {
				/* Stop may have sent its cancel before the request went out. */
				(void)remote_name_cancel(&addr);
				return false;
			}

			return true;
		}

		(void)k_mutex_lock(&discovery_lock, K_FOREVER);
		if (discovery_starts == starts && atomic_test_bit(bt_dev.flags, BT_DEV_INQUIRY)) {
			result->_priv.resolve_state = RESOLVE_REMOTE_NAME_RESOLVED;
		}
		(void)k_mutex_unlock(&discovery_lock);
	}
}

static void discovery_complete(uint32_t starts)
{
	struct bt_br_discovery_result *results;
	size_t count;
	struct bt_br_discovery_cb *listener, *next;
	(void)k_mutex_lock(&discovery_lock, K_FOREVER);

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_INQUIRY) || discovery_starts != starts) {
		(void)k_mutex_unlock(&discovery_lock);
		return;
	}
	atomic_clear_bit(bt_dev.flags, BT_DEV_INQUIRY);
	results = discovery_results;
	count = discovery_results_count;

	/* Reset before reporting, a listener may start a new discovery */
	discovery_reset_locked();
	(void)k_mutex_unlock(&discovery_lock);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&discovery_cbs, listener, next, node) {
		if (listener->timeout != NULL) {
			listener->timeout(results, count);
		}

		/* A listener may have restarted discovery with the same storage. */
		(void)k_mutex_lock(&discovery_lock, K_FOREVER);
		if (discovery_starts != starts) {
			(void)k_mutex_unlock(&discovery_lock);
			return;
		}
		(void)k_mutex_unlock(&discovery_lock);
	}
}

static void report_discovery_results(uint32_t starts)
{
	size_t i;

	(void)k_mutex_lock(&discovery_lock, K_FOREVER);
	if (!atomic_test_bit(bt_dev.flags, BT_DEV_INQUIRY) || discovery_starts != starts) {
		(void)k_mutex_unlock(&discovery_lock);
		return;
	}

	for (i = 0; i < discovery_results_count; i++) {
		struct bt_br_discovery_priv *priv = &discovery_results[i]._priv;

		priv->resolve_state = RESOLVE_REMOTE_NAME_PENDING;
	}
	(void)k_mutex_unlock(&discovery_lock);

	if (check_request_name(starts)) {
		return;
	}

	discovery_complete(starts);
}

void bt_hci_inquiry_complete(struct net_buf *buf)
{
	struct bt_hci_evt_inquiry_complete *evt = (void *)buf->data;
	(void)k_mutex_lock(&discovery_lock, K_FOREVER);
	uint32_t starts;

	/* A result queued for an older discovery must not complete the new one. */
	if (!discovery_rx_current_locked(buf)) {
		if (!atomic_test_bit(bt_dev.flags, BT_DEV_INQUIRY)) {
			discovery_inquiry_complete_dropped = true;
		}
		/* An Inquiry Complete handled while no discovery is active, or
		 * queued for an older one, can be the one owed after a failed
		 * Inquiry Cancel.
		 */
		atomic_clear_bit(bt_dev.flags, BT_DEV_INQUIRY_CANCEL_FAILED);
		(void)k_mutex_unlock(&discovery_lock);
		return;
	}

	/* The inquiry that stop failed to cancel, a new one may have started */
	if (atomic_test_and_clear_bit(bt_dev.flags, BT_DEV_INQUIRY_CANCEL_FAILED)) {
		(void)k_mutex_unlock(&discovery_lock);
		return;
	}

	discovery_inquiry_complete = true;
	starts = discovery_rx_starts(buf);
	(void)k_mutex_unlock(&discovery_lock);

	if (evt->status) {
		LOG_ERR("Failed to complete inquiry");
	}

	report_discovery_results(starts);
}

/* Called with discovery_lock held */
static struct bt_br_discovery_result *find_resolving_result(const bt_addr_t *addr)
{
	size_t i;

	for (i = 0; i < discovery_results_count; i++) {
		if (bt_addr_eq(addr, &discovery_results[i].addr) &&
		    discovery_results[i]._priv.resolve_state == RESOLVE_REMOTE_NAME_RESOLVING) {
			return &discovery_results[i];
		}
	}

	return NULL;
}

/* Called with discovery_lock held */
static struct bt_br_discovery_result *get_result_slot(const bt_addr_t *addr, int8_t rssi)
{
	struct bt_br_discovery_result *result = NULL;
	size_t i;

	/* check if already present in results */
	for (i = 0; i < discovery_results_count; i++) {
		if (bt_addr_eq(addr, &discovery_results[i].addr)) {
			return &discovery_results[i];
		}
	}

	/* Pick a new slot (if available) */
	if (discovery_results_count < discovery_results_size) {
		bt_addr_copy(&discovery_results[discovery_results_count].addr, addr);
		return &discovery_results[discovery_results_count++];
	}

	/* ignore if invalid RSSI */
	if (rssi == RSSI_INVALID) {
		return NULL;
	}

	/*
	 * Pick slot with smallest RSSI that is smaller then passed RSSI
	 * TODO handle TX if present
	 */
	for (i = 0; i < discovery_results_size; i++) {
		if (discovery_results[i].rssi > rssi) {
			continue;
		}

		if (!result || result->rssi > discovery_results[i].rssi) {
			result = &discovery_results[i];
		}
	}

	if (result) {
		LOG_DBG("Reusing slot (old %s rssi %d dBm)", bt_addr_str(&result->addr),
			result->rssi);

		bt_addr_copy(&result->addr, addr);
	}

	return result;
}

void bt_hci_inquiry_result_with_rssi(struct net_buf *buf)
{
	uint8_t num_reports = net_buf_pull_u8(buf);
	uint32_t starts;

	LOG_DBG("number of results: %u", num_reports);

	while (num_reports--) {
		struct bt_hci_evt_inquiry_result_with_rssi *evt;
		struct bt_br_discovery_result *result;
		struct bt_br_discovery_priv *priv;

		if (buf->len < sizeof(*evt)) {
			LOG_ERR("Unexpected end to buffer");
			return;
		}

		evt = net_buf_pull_mem(buf, sizeof(*evt));
		LOG_DBG("%s rssi %d dBm", bt_addr_str(&evt->addr), evt->rssi);

		(void)k_mutex_lock(&discovery_lock, K_FOREVER);
		if (!discovery_rx_current_locked(buf)) {
			(void)k_mutex_unlock(&discovery_lock);
			return;
		}
		starts = discovery_rx_starts(buf);

		result = get_result_slot(&evt->addr, evt->rssi);
		if (result == NULL) {
			(void)k_mutex_unlock(&discovery_lock);
			return;
		}

		priv = &result->_priv;
		priv->pscan_rep_mode = evt->pscan_rep_mode;
		priv->clock_offset = evt->clock_offset;

		memcpy(result->cod, evt->cod, 3);
		result->rssi = evt->rssi;

		/* we could reuse slot so make sure EIR is cleared */
		(void)memset(result->eir, 0, sizeof(result->eir));
		(void)k_mutex_unlock(&discovery_lock);

		if (!discovery_recv(result, starts)) {
			return;
		}
	}
}

void bt_hci_extended_inquiry_result(struct net_buf *buf)
{
	struct bt_hci_evt_extended_inquiry_result *evt = (void *)buf->data;
	struct bt_br_discovery_result *result;
	struct bt_br_discovery_priv *priv;
	(void)k_mutex_lock(&discovery_lock, K_FOREVER);
	uint32_t starts;

	if (!discovery_rx_current_locked(buf)) {
		(void)k_mutex_unlock(&discovery_lock);
		return;
	}
	starts = discovery_rx_starts(buf);

	LOG_DBG("%s rssi %d dBm", bt_addr_str(&evt->addr), evt->rssi);

	result = get_result_slot(&evt->addr, evt->rssi);
	if (result == NULL) {
		(void)k_mutex_unlock(&discovery_lock);
		return;
	}

	priv = &result->_priv;
	priv->pscan_rep_mode = evt->pscan_rep_mode;
	priv->clock_offset = evt->clock_offset;

	result->rssi = evt->rssi;
	memcpy(result->cod, evt->cod, 3);
	memcpy(result->eir, evt->eir, sizeof(result->eir));
	(void)k_mutex_unlock(&discovery_lock);

	(void)discovery_recv(result, starts);
}

void bt_hci_remote_name_request_complete(struct net_buf *buf)
{
	struct bt_hci_evt_remote_name_req_complete *evt = (void *)buf->data;
	struct bt_br_discovery_result *result;
	struct bt_br_discovery_priv *priv;
	uint32_t starts;
	int eir_len = 240;
	uint8_t *eir;
	(void)k_mutex_lock(&discovery_lock, K_FOREVER);

	if (!discovery_rx_current_locked(buf)) {
		(void)k_mutex_unlock(&discovery_lock);
		return;
	}
	starts = discovery_rx_starts(buf);

	/* A request cancelled by a stop completes after it, maybe once a new
	 * discovery has started
	 */
	result = find_resolving_result(&evt->bdaddr);
	if (result == NULL) {
		(void)k_mutex_unlock(&discovery_lock);
		return;
	}

	priv = &result->_priv;
	priv->resolve_state = RESOLVE_REMOTE_NAME_RESOLVED;

	if (evt->status) {
		(void)k_mutex_unlock(&discovery_lock);
		goto check_names;
	}

	eir = result->eir;

	while (eir_len) {
		if (eir_len < 2) {
			break;
		}

		/* Look for early termination */
		if (!eir[0]) {
			size_t name_len;

			eir_len -= 2;

			/* name is null terminated */
			name_len = strlen((const char *)evt->name);

			if (name_len > eir_len) {
				eir[0] = eir_len + 1;
				eir[1] = EIR_SHORT_NAME;
			} else {
				eir[0] = name_len + 1;
				eir[1] = EIR_SHORT_NAME;
			}

			memcpy(&eir[2], evt->name, eir[0] - 1);

			break;
		}

		/* Check if field length is correct */
		if (eir[0] > eir_len - 1) {
			break;
		}

		/* next EIR Structure */
		eir_len -= eir[0] + 1;
		eir += eir[0] + 1;
	}

	(void)k_mutex_unlock(&discovery_lock);

	if (!discovery_recv(result, starts)) {
		return;
	}

check_names:
	/* if still need to request name */
	if (check_request_name(starts)) {
		return;
	}

	/* all names resolved, report discovery results */
	discovery_complete(starts);
}

void bt_hci_read_remote_features_complete(struct net_buf *buf)
{
	struct bt_hci_evt_remote_features *evt = (void *)buf->data;
	uint16_t handle = sys_le16_to_cpu(evt->handle);
	struct bt_hci_cp_read_remote_ext_features *cp;
	struct bt_conn *conn;

	LOG_DBG("status 0x%02x handle %u", evt->status, handle);

	conn = bt_conn_lookup_handle(handle, BT_CONN_TYPE_BR);
	if (!conn) {
		LOG_ERR("Can't find conn for handle %u", handle);
		return;
	}

	if (evt->status) {
		goto done;
	}

	memcpy(conn->br.features[0], evt->features, sizeof(evt->features));

	if (!BT_FEAT_EXT_FEATURES(conn->br.features)) {
		goto done;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		goto done;
	}

	/* Read remote host features (page 1) */
	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = evt->handle;
	cp->page = 0x01;

	bt_hci_cmd_send_sync(BT_HCI_OP_READ_REMOTE_EXT_FEATURES, net_buf_take_plain(&buf), NULL);

done:
	bt_conn_unref(conn);
}

void bt_hci_read_remote_ext_features_complete(struct net_buf *buf)
{
	struct bt_hci_evt_remote_ext_features *evt = (void *)buf->data;
	uint16_t handle = sys_le16_to_cpu(evt->handle);
	struct bt_conn *conn;

	LOG_DBG("status 0x%02x handle %u", evt->status, handle);

	conn = bt_conn_lookup_handle(handle, BT_CONN_TYPE_BR);
	if (!conn) {
		LOG_ERR("Can't find conn for handle %u", handle);
		return;
	}

	if (!evt->status && evt->page == 0x01) {
		memcpy(conn->br.features[1], evt->features, sizeof(conn->br.features[1]));
	}

	bt_conn_unref(conn);
}

void bt_hci_role_change(struct net_buf *buf)
{
	struct bt_hci_evt_role_change *evt = (void *)buf->data;
	struct bt_conn *conn;

	LOG_DBG("status 0x%02x role %u addr %s", evt->status, evt->role, bt_addr_str(&evt->bdaddr));

	conn = bt_conn_lookup_addr_br(&evt->bdaddr);
	if (!conn) {
		LOG_ERR("Can't find conn for %s", bt_addr_str(&evt->bdaddr));
		return;
	}

	if (evt->status == 0) {
		if (evt->role == BT_HCI_ROLE_PERIPHERAL) {
			conn->role = BT_CONN_ROLE_PERIPHERAL;
		} else {
			conn->role = BT_CONN_ROLE_CENTRAL;
		}
	}

	bt_conn_br_role_changed(conn, evt->status);

	bt_conn_unref(conn);
}

void bt_hci_max_slots_change(struct net_buf *buf)
{
	struct bt_hci_evt_max_slots_change *evt = (void *)buf->data;
	uint16_t handle = sys_le16_to_cpu(evt->handle);
	uint8_t max_slots = evt->lmp_max_slots;
	struct bt_conn *conn;

	if (max_slots != 1U && max_slots != 3U && max_slots != 5U) {
		LOG_ERR("Invalid max slots %u for handle %u", max_slots, handle);
		return;
	}

	conn = bt_conn_lookup_handle(handle, BT_CONN_TYPE_BR);
	if (conn == NULL) {
		LOG_ERR("Can't find conn for handle %u", handle);
		return;
	}

	LOG_DBG("handle %u max slots %u", handle, max_slots);

	bt_conn_unref(conn);
}

void bt_hci_conn_pkt_type_changed(struct net_buf *buf)
{
	struct bt_hci_evt_conn_pkt_type_changed *evt = (void *)buf->data;
	uint16_t handle = sys_le16_to_cpu(evt->handle);
	uint16_t packet_type = sys_le16_to_cpu(evt->packet_type);
	struct bt_conn *conn;

	LOG_DBG("status 0x%02x handle %u packet_type 0x%04x", evt->status, handle, packet_type);

	conn = bt_conn_lookup_handle(handle, BT_CONN_TYPE_BR);
	if (conn == NULL) {
		LOG_ERR("Can't find conn for handle %u", handle);
		return;
	}

	bt_conn_br_packet_type_changed(conn, evt->status, packet_type);

	bt_conn_unref(conn);
}

#if defined(CONFIG_BT_POWER_MODE_CONTROL)
void bt_hci_link_mode_change(struct net_buf *buf)
{
	struct bt_hci_evt_mode_change *evt = (void *)buf->data;
	uint16_t handle = sys_le16_to_cpu(evt->handle);
	uint16_t interval = sys_le16_to_cpu(evt->interval);
	struct bt_conn *conn;

	conn = bt_conn_lookup_handle(handle, BT_CONN_TYPE_BR);
	if (!conn) {
		LOG_ERR("Can't find conn for handle 0x%x", handle);
		return;
	}

	if (conn->state != BT_CONN_CONNECTED) {
		LOG_ERR("Invalid state %d", conn->state);
		bt_conn_unref(conn);
		return;
	}

	if (evt->status) {
		LOG_ERR("Error %d, type %d", evt->status, conn->type);
		bt_conn_unref(conn);
		return;
	}

	LOG_DBG("hdl 0x%x mode %d interval %d", handle, evt->mode, interval);

	conn->br.mode = evt->mode;
	bt_conn_notify_mode_changed(conn, evt->mode, interval);
	bt_conn_unref(conn);
}
#endif /* CONFIG_BT_POWER_MODE_CONTROL */

static int read_ext_features(void)
{
	int i;

	/* Read Local Supported Extended Features */
	for (i = 1; i < LMP_FEAT_PAGES_COUNT; i++) {
		struct bt_hci_cp_read_local_ext_features *cp;
		struct bt_hci_rp_read_local_ext_features *rp;
		struct net_buf *buf, *rsp;
		int err;

		buf = bt_hci_cmd_alloc(K_FOREVER);
		if (!buf) {
			return -ENOBUFS;
		}

		cp = net_buf_add(buf, sizeof(*cp));
		cp->page = i;

		err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_LOCAL_EXT_FEATURES,
					   net_buf_take_plain(&buf), &rsp);
		if (err) {
			return err;
		}

		rp = (void *)rsp->data;

		memcpy(&bt_dev.features[i], rp->ext_features, sizeof(bt_dev.features[i]));

		if (rp->max_page <= i) {
			net_buf_unref(rsp);
			break;
		}

		net_buf_unref(rsp);
	}

	return 0;
}

static void device_supported_pkt_type(void)
{
	/* Device supported features and sco packet types */
	if (BT_FEAT_LMP_SCO_CAPABLE(bt_dev.features)) {
		bt_dev.br.esco_pkt_type |= (HCI_PKT_TYPE_SCO_HV1);
	}

	if (BT_FEAT_HV2_PKT(bt_dev.features)) {
		bt_dev.br.esco_pkt_type |= (HCI_PKT_TYPE_SCO_HV2);
	}

	if (BT_FEAT_HV3_PKT(bt_dev.features)) {
		bt_dev.br.esco_pkt_type |= (HCI_PKT_TYPE_SCO_HV3);
	}

	if (BT_FEAT_LMP_ESCO_CAPABLE(bt_dev.features)) {
		bt_dev.br.esco_pkt_type |= (HCI_PKT_TYPE_ESCO_EV3);
	}

	if (BT_FEAT_EV4_PKT(bt_dev.features)) {
		bt_dev.br.esco_pkt_type |= (HCI_PKT_TYPE_ESCO_EV4);
	}

	if (BT_FEAT_EV5_PKT(bt_dev.features)) {
		bt_dev.br.esco_pkt_type |= (HCI_PKT_TYPE_ESCO_EV5);
	}

	if (BT_FEAT_2EV3_PKT(bt_dev.features)) {
		bt_dev.br.esco_pkt_type |= (HCI_PKT_TYPE_ESCO_2EV3);
	}

	if (BT_FEAT_3EV3_PKT(bt_dev.features)) {
		bt_dev.br.esco_pkt_type |= (HCI_PKT_TYPE_ESCO_3EV3);
	}

	if (BT_FEAT_3SLOT_PKT(bt_dev.features)) {
		bt_dev.br.esco_pkt_type |= (HCI_PKT_TYPE_ESCO_2EV5 | HCI_PKT_TYPE_ESCO_3EV5);
	}
}

static void read_sco_buffer_size_complete(struct bt_hci_rp_read_buffer_size *rp)
{
	uint16_t sco_pkts;

	bt_dev.br.sco_mtu = rp->sco_max_len;
	sco_pkts = sys_le16_to_cpu(rp->sco_max_num);

	LOG_DBG("SCO BR/EDR buffers: pkts %u mtu %u", sco_pkts, bt_dev.br.sco_mtu);

	if (rp->sco_max_len == 0 || sco_pkts == 0) {
		/* Clear bt_dev.br.sco_mtu if sco_pkts is 0. */
		bt_dev.br.sco_mtu = 0;
		LOG_WRN("Voice over HCI unsupported");
		return;
	}

	k_sem_init(&bt_dev.br.sco_pkts, sco_pkts, sco_pkts);
}

static void read_buffer_size_complete(struct net_buf *buf)
{
	struct bt_hci_rp_read_buffer_size *rp = (void *)buf->data;
	uint16_t pkts;

	LOG_DBG("status 0x%02x", rp->status);

	bt_dev.br.mtu = sys_le16_to_cpu(rp->acl_max_len);
	pkts = sys_le16_to_cpu(rp->acl_max_num);

	LOG_DBG("ACL BR/EDR buffers: pkts %u mtu %u", pkts, bt_dev.br.mtu);

	k_sem_init(&bt_dev.br.pkts, pkts, pkts);

	if (IS_ENABLED(CONFIG_BT_VOICE_OVER_HCI)) {
		read_sco_buffer_size_complete(rp);
	}
}

#define SCO_H2C_FC_ENABLED(_fc) ((_fc) == BT_HCI_SYNC_FLOW_ENABLE)

static int read_sync_flow_control_enable(void)
{
	struct net_buf *buf;
	struct net_buf *rsp = NULL;
	struct bt_hci_rp_read_sync_flow_enable *rp;
	int err;

	/* Do nothing if command not supported by the controller */
	if (!bt_dev_cmd_supported(BT_DEV_CMD_READ_SYNC_FLOW_ENABLE)) {
		return 0;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}
	err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_SYNC_FLOW_ENABLE, net_buf_take_plain(&buf), &rsp);
	if (err != 0) {
		return err;
	}

	if (rsp == NULL) {
		return -EIO;
	}

	if (rsp->len < sizeof(*rp)) {
		net_buf_unref(rsp);
		return -ENODATA;
	}

	rp = (void *)rsp->data;
	if (rp->status != BT_HCI_ERR_SUCCESS) {
		net_buf_unref(rsp);
		return -EIO;
	}

	bt_dev.br.sco_h2c_fc_enabled = SCO_H2C_FC_ENABLED(rp->sync_flow_enable);
	net_buf_unref(rsp);
	return 0;
}

static int write_sync_flow_control_enable(uint8_t sync_flow_enable)
{
	struct net_buf *buf;
	struct bt_hci_cp_write_sync_flow_enable *cp;
	int err;

	/* Use the controller's current setting if it cannot be written. */
	if (!bt_dev_cmd_supported(BT_DEV_CMD_WRITE_SYNC_FLOW_ENABLE)) {
		return read_sync_flow_control_enable();
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->sync_flow_enable = sync_flow_enable;
	err = bt_hci_cmd_send_sync(BT_HCI_OP_WRITE_SYNC_FLOW_ENABLE, net_buf_take_plain(&buf),
				   NULL);
	if (err == 0) {
		bt_dev.br.sco_h2c_fc_enabled = SCO_H2C_FC_ENABLED(sync_flow_enable);
	}

	return err;
}

int bt_br_init(void)
{
	struct net_buf *buf;
	struct bt_hci_cp_write_ssp_mode *ssp_cp;
	struct bt_hci_cp_write_inquiry_mode *inq_cp;
	struct bt_hci_rp_read_default_link_policy_settings *rp;
	struct net_buf *rsp;
	int err;
	uint16_t default_link_policy_settings;
	uint16_t policy_setting;

	/* Read extended local features */
	if (BT_FEAT_EXT_FEATURES(bt_dev.features)) {
		err = read_ext_features();
		if (err) {
			return err;
		}
	}

	/* Add local supported packet types to bt_dev */
	device_supported_pkt_type();

	/* Get BR/EDR buffer size */
	err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_BUFFER_SIZE, NULL, &buf);
	if (err) {
		return err;
	}

	read_buffer_size_complete(buf);
	net_buf_unref(buf);

	/* Set SSP mode */
	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	ssp_cp = net_buf_add(buf, sizeof(*ssp_cp));
	ssp_cp->mode = 0x01;
	err = bt_hci_cmd_send_sync(BT_HCI_OP_WRITE_SSP_MODE, net_buf_take_plain(&buf), NULL);
	if (err) {
		return err;
	}

	/* Enable Inquiry results with RSSI or extended Inquiry */
	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	inq_cp = net_buf_add(buf, sizeof(*inq_cp));
	inq_cp->mode = 0x02;
	err = bt_hci_cmd_send_sync(BT_HCI_OP_WRITE_INQUIRY_MODE, net_buf_take_plain(&buf), NULL);
	if (err) {
		return err;
	}

	/* Skip if settings commit will handle the name (dynamic + settings). */
	if (!(IS_ENABLED(CONFIG_BT_DEVICE_NAME_DYNAMIC) &&
	      IS_ENABLED(CONFIG_BT_SETTINGS))) {
		err = bt_br_write_local_name(CONFIG_BT_DEVICE_NAME);
		if (err) {
			return err;
		}
	}

	/* Set Class of device */
	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	net_buf_add_le24(buf, CONFIG_BT_COD);

	err = bt_hci_cmd_send_sync(BT_HCI_OP_WRITE_CLASS_OF_DEVICE, net_buf_take_plain(&buf), NULL);
	if (err) {
		return err;
	}

	/* Set page timeout*/
	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	net_buf_add_le16(buf, CONFIG_BT_PAGE_TIMEOUT);

	err = bt_hci_cmd_send_sync(BT_HCI_OP_WRITE_PAGE_TIMEOUT, net_buf_take_plain(&buf), NULL);
	if (err) {
		return err;
	}

	/* Enable BR/EDR SC if supported */
	if (BT_FEAT_SC(bt_dev.features)) {
		struct bt_hci_cp_write_sc_host_supp *sc_cp;

		buf = bt_hci_cmd_alloc(K_FOREVER);
		if (!buf) {
			return -ENOBUFS;
		}

		sc_cp = net_buf_add(buf, sizeof(*sc_cp));
		sc_cp->sc_support = 0x01;

		err = bt_hci_cmd_send_sync(BT_HCI_OP_WRITE_SC_HOST_SUPP, net_buf_take_plain(&buf),
					   NULL);
		if (err) {
			return err;
		}
	}

	if (bt_dev_cmd_supported(BT_DEV_CMD_SET_MIN_ENCRYPTION_KEY_SIZE)) {
		struct bt_hci_cp_set_min_encryption_key_size *key_size_cp;

		buf = bt_hci_cmd_alloc(K_FOREVER);
		if (!buf) {
			return -ENOBUFS;
		}

		key_size_cp = net_buf_add(buf, sizeof(*key_size_cp));
		key_size_cp->min_encryption_key_size = CONFIG_BT_BR_MIN_ENC_KEY_SIZE;

		/* Not fatal: br_sufficient_key_size() checks the negotiated size in any case */
		err = bt_hci_cmd_send_sync(BT_HCI_OP_SET_MIN_ENCRYPTION_KEY_SIZE, buf, NULL);
		if (err != 0) {
			LOG_WRN("Failed to set minimum encryption key size (err %d)", err);
		}
	}

	err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_DEFAULT_LINK_POLICY_SETTINGS, NULL, &rsp);
	if (err) {
		return err;
	}

	rp = (void *)rsp->data;
	default_link_policy_settings = sys_le16_to_cpu(rp->default_link_policy_settings);
	net_buf_drop(&rsp);

	policy_setting = default_link_policy_settings;

	policy_setting &= ~BT_HCI_LINK_POLICY_SETTINGS_ENABLE_ROLE_SWITCH;
	policy_setting &= ~BT_HCI_LINK_POLICY_SETTINGS_ENABLE_SNIFF_SWITCH;

	if (IS_ENABLED(CONFIG_BT_DEFAULT_ROLE_SWITCH_ENABLE)) {
		policy_setting |= BT_HCI_LINK_POLICY_SETTINGS_ENABLE_ROLE_SWITCH;
	}

	if (IS_ENABLED(CONFIG_BT_DEFAULT_SNIFF_MODE_ENABLE)) {
		policy_setting |= BT_HCI_LINK_POLICY_SETTINGS_ENABLE_SNIFF_SWITCH;
	}

	if (default_link_policy_settings != policy_setting) {
		struct bt_hci_cp_write_default_link_policy_settings *policy_cp;

		buf = bt_hci_cmd_alloc(K_FOREVER);
		if (!buf) {
			return -ENOBUFS;
		}

		policy_cp = net_buf_add(buf, sizeof(*policy_cp));
		policy_cp->default_link_policy_settings = sys_cpu_to_le16(policy_setting);

		err = bt_hci_cmd_send_sync(BT_HCI_OP_WRITE_DEFAULT_LINK_POLICY_SETTINGS,
					   net_buf_take_plain(&buf), NULL);
		if (err) {
			return err;
		}
	}

	if (IS_ENABLED(CONFIG_BT_VOICE_OVER_HCI)) {
		bt_dev.br.sco_h2c_fc_enabled = false;
		err = write_sync_flow_control_enable(BT_HCI_SYNC_FLOW_ENABLE);
		if (err != 0) {
			LOG_WRN("Failed to enable SCO Host-to-Controller flow control (%d)", err);
		}
		LOG_DBG("SCO H2C flow control: %s", bt_dev.br.sco_h2c_fc_enabled ? "on" : "off");
	}

	return 0;
}

static int br_start_inquiry(const struct bt_br_discovery_param *param)
{
	const uint8_t iac[3] = {0x33, 0x8b, 0x9e};
	struct bt_hci_op_inquiry *cp;
	struct net_buf *buf;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));

	cp->length = param->length;
	cp->num_rsp = 0xff; /* we limit discovery only by time */

	memcpy(cp->lap, iac, 3);
	if (param->limited) {
		cp->lap[0] = 0x00;
	}

	return bt_hci_cmd_send_sync(BT_HCI_OP_INQUIRY, net_buf_take_plain(&buf), NULL);
}

static bool valid_br_discov_param(const struct bt_br_discovery_param *param, size_t num_results)
{
	if (!num_results || num_results > 255) {
		return false;
	}

	if (!param->length || param->length > 0x30) {
		return false;
	}

	return true;
}

int bt_br_discovery_start(const struct bt_br_discovery_param *param,
			  struct bt_br_discovery_result *results, size_t cnt)
{
	int err;

	LOG_DBG("");

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	if (!BT_FEAT_BREDR(bt_dev.features)) {
		return -ENOTSUP;
	}

	if (!valid_br_discov_param(param, cnt)) {
		return -EINVAL;
	}

	err = k_mutex_lock(&discovery_mutex, K_NO_WAIT);
	if (err != 0) {
		return -EBUSY;
	}

	(void)k_mutex_lock(&discovery_lock, K_FOREVER);
	if (atomic_test_bit(bt_dev.flags, BT_DEV_INQUIRY)) {
		(void)k_mutex_unlock(&discovery_lock);
		(void)k_mutex_unlock(&discovery_mutex);
		return -EALREADY;
	}
	(void)k_mutex_unlock(&discovery_lock);

	err = br_start_inquiry(param);
	if (err != 0) {
		(void)k_mutex_unlock(&discovery_mutex);
		return err;
	}

	(void)memset(results, 0, sizeof(*results) * cnt);

	/* Publish the storage before marking the discovery active */
	(void)k_mutex_lock(&discovery_lock, K_FOREVER);
	discovery_results = results;
	discovery_results_size = cnt;
	discovery_results_count = 0;
	discovery_starts++;
	if (discovery_starts == 0U) {
		/* Zero marks an event that was not queued for an active discovery. */
		discovery_starts++;
	}
	discovery_inquiry_complete = false;
	discovery_inquiry_complete_dropped = false;
	(void)atomic_set(&discovery_rx_gen, (atomic_val_t)discovery_starts);
	atomic_set_bit(bt_dev.flags, BT_DEV_INQUIRY);
	(void)k_mutex_unlock(&discovery_lock);

	(void)k_mutex_unlock(&discovery_mutex);

	return 0;
}

int bt_br_discovery_stop(void)
{
	struct bt_br_discovery_result *results;
	size_t count;
	bool inquiry_complete;
	int err;
	size_t i;

	LOG_DBG("");

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	err = k_mutex_lock(&discovery_mutex, K_NO_WAIT);
	if (err != 0) {
		return -EBUSY;
	}

	/* Retire the discovery and detach the storage: once the flag is clear
	 * the event handlers neither write the storage nor call recv callbacks.
	 */
	(void)k_mutex_lock(&discovery_lock, K_FOREVER);
	if (!atomic_test_and_clear_bit(bt_dev.flags, BT_DEV_INQUIRY)) {
		(void)k_mutex_unlock(&discovery_lock);
		(void)k_mutex_unlock(&discovery_mutex);
		return -EALREADY;
	}
	results = discovery_results;
	count = discovery_results_count;
	inquiry_complete = discovery_inquiry_complete;
	discovery_reset_locked();
	(void)k_mutex_unlock(&discovery_lock);

	for (i = 0; i < count; i++) {
		struct bt_br_discovery_priv *priv = &results[i]._priv;

		if (priv->resolve_state != RESOLVE_REMOTE_NAME_RESOLVING) {
			continue;
		}

		(void)remote_name_cancel(&results[i].addr);
	}

	/* The Host is only told to issue Inquiry Cancel before the Inquiry
	 * Complete event (Core Specification 6.3, Vol 4, Part E, Section 7.1.2),
	 * so skip the cancel once names are being resolved.
	 */
	if (!inquiry_complete) {
		err = bt_hci_cmd_send_sync(BT_HCI_OP_INQUIRY_CANCEL, NULL, NULL);
		/* If the cancel fails the inquiry was not cancelled, and its
		 * Inquiry Complete (Core Specification 6.3, Vol 4, Part E,
		 * Section 7.1.1) may be handled once a new discovery has started.
		 */
		if (err != 0) {
			LOG_DBG("Inquiry Cancel failed (err %d)", err);
			(void)k_mutex_lock(&discovery_lock, K_FOREVER);
			if (!discovery_inquiry_complete_dropped) {
				atomic_set_bit(bt_dev.flags, BT_DEV_INQUIRY_CANCEL_FAILED);
			}
			(void)k_mutex_unlock(&discovery_lock);
		}
	}

	(void)k_mutex_unlock(&discovery_mutex);

	return 0;
}

void bt_br_discovery_cb_register(struct bt_br_discovery_cb *cb)
{
	sys_slist_append(&discovery_cbs, &cb->node);
}

void bt_br_discovery_cb_unregister(struct bt_br_discovery_cb *cb)
{
	sys_slist_find_and_remove(&discovery_cbs, &cb->node);
}

static int write_scan_enable(uint8_t scan)
{
	struct net_buf *buf;
	int err;

	LOG_DBG("type %u", scan);

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	net_buf_add_u8(buf, scan);
	err = bt_hci_cmd_send_sync(BT_HCI_OP_WRITE_SCAN_ENABLE, net_buf_take_plain(&buf), NULL);
	if (err) {
		return err;
	}

	atomic_set_bit_to(bt_dev.flags, BT_DEV_ISCAN, (scan & BT_BREDR_SCAN_INQUIRY));
	atomic_set_bit_to(bt_dev.flags, BT_DEV_PSCAN, (scan & BT_BREDR_SCAN_PAGE));

	return 0;
}

int bt_br_set_connectable(bool enable, bt_br_conn_req_func_t func)
{
	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	if (!BT_FEAT_BREDR(bt_dev.features)) {
		return -ENOTSUP;
	}

	if (enable) {
		if (atomic_test_bit(bt_dev.flags, BT_DEV_PSCAN)) {
			return -EALREADY;
		}

		br_conn_req_func = func;
		return write_scan_enable(BT_BREDR_SCAN_PAGE);
	}

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_PSCAN)) {
		return -EALREADY;
	}

	return write_scan_enable(BT_BREDR_SCAN_DISABLED);
}

#define BT_LIAC 0x9e8b00
#define BT_GIAC 0x9e8b33

static int bt_br_write_current_iac_lap(bool limited)
{
	struct bt_hci_cp_write_current_iac_lap *iac_lap;
	struct net_buf *buf;
	uint8_t param_len;
	uint8_t num_current_iac = limited ? 2 : 1;

	LOG_DBG("limited discoverable mode? %s", limited ? "Yes" : "No");

	param_len = sizeof(*iac_lap) + (num_current_iac * sizeof(struct bt_hci_iac_lap));

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	iac_lap = net_buf_add(buf, param_len);
	iac_lap->num_current_iac = num_current_iac;
	sys_put_le24(BT_GIAC, iac_lap->lap[0].iac);
	if (num_current_iac > 1) {
		sys_put_le24(BT_LIAC, iac_lap->lap[1].iac);
	}

	return bt_hci_cmd_send_sync(BT_HCI_OP_WRITE_CURRENT_IAC_LAP, net_buf_take_plain(&buf),
				    NULL);
}

#define BT_COD_MAJOR_SVC_CLASS_LIMITED_DISCOVER BIT(13)

static int bt_br_read_cod(uint32_t *cod)
{
	struct net_buf *rsp;
	struct bt_hci_rp_read_class_of_device *rp;
	int err;

	LOG_DBG("Read COD");

	if (cod == NULL) {
		return -EINVAL;
	}

	/* Read Class of device */
	err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_CLASS_OF_DEVICE, NULL, &rsp);
	if (err) {
		LOG_WRN("Fail to read COD");
		return err;
	}

	if (!rsp || (rsp->len < sizeof(*rp))) {
		LOG_WRN("Invalid response");
		return -EIO;
	}

	rp = (void *)rsp->data;
	*cod = sys_get_le24(rp->class_of_device);

	LOG_DBG("Current COD %06x", *cod);

	net_buf_unref(rsp);

	return 0;
}

static int bt_br_write_cod(uint32_t cod)
{
	struct net_buf *buf;

	/* Set Class of device */
	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	net_buf_add_le24(buf, cod);

	return bt_hci_cmd_send_sync(BT_HCI_OP_WRITE_CLASS_OF_DEVICE, net_buf_take_plain(&buf),
				    NULL);
}

static int bt_br_update_cod(bool limited)
{
	int err;
	uint32_t cod;

	LOG_DBG("Update COD");

	err = bt_br_read_cod(&cod);
	if (err) {
		return err;
	}

	if (limited) {
		cod |= BT_COD_MAJOR_SVC_CLASS_LIMITED_DISCOVER;
	} else {
		cod &= ~BT_COD_MAJOR_SVC_CLASS_LIMITED_DISCOVER;
	}

	err = bt_br_write_cod(cod);
	return err;
}

static void bt_br_limited_discoverable_timeout_handler(struct k_work *work)
{
	int err;

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_LIMITED_DISCOVERABLE_MODE)) {
		LOG_INF("Limited discoverable mode has been disabled");
		return;
	}

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		/* bt_disable() is in progress or has completed, so the
		 * transport may already be closed and no HCI commands can be
		 * sent here. The controller scan state is handled by the
		 * disable procedure itself (HCI Reset), or deliberately left
		 * intact for controllers with the no-reset quirk. If
		 * disabling fails and the stack resumes operation,
		 * BT_DEV_READY gets restored with this timer still armed, so
		 * the limited discoverable deadline keeps being honored.
		 */
		return;
	}

	err = bt_br_set_discoverable(false, false);
	if (err) {
		LOG_WRN("Disable discoverable failure (err %d)", err);
	}
}

/* Work used for limited discoverable mode time span */
static K_WORK_DELAYABLE_DEFINE(bt_br_limited_discoverable_timeout,
			       bt_br_limited_discoverable_timeout_handler);

int bt_br_set_discoverable(bool enable, bool limited)
{
	int err;

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	if (!BT_FEAT_BREDR(bt_dev.features)) {
		return -ENOTSUP;
	}

	if (enable) {
		if (atomic_test_bit(bt_dev.flags, BT_DEV_ISCAN)) {
			return -EALREADY;
		}

		if (!atomic_test_bit(bt_dev.flags, BT_DEV_PSCAN)) {
			return -EPERM;
		}

		err = bt_br_write_current_iac_lap(limited);
		if (err) {
			return err;
		}

		err = bt_br_update_cod(limited);
		if (err) {
			return err;
		}

		err = write_scan_enable(BT_BREDR_SCAN_INQUIRY | BT_BREDR_SCAN_PAGE);
		if (!err && (limited == true)) {
			atomic_set_bit(bt_dev.flags, BT_DEV_LIMITED_DISCOVERABLE_MODE);
			bt_work_reschedule(&bt_br_limited_discoverable_timeout,
					   K_SECONDS(CONFIG_BT_LIMITED_DISCOVERABLE_DURATION));
		}
		return err;
	}

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_ISCAN)) {
		return -EALREADY;
	}

	err = write_scan_enable(BT_BREDR_SCAN_PAGE);
	if (err) {
		return err;
	}

	if (atomic_test_bit(bt_dev.flags, BT_DEV_LIMITED_DISCOVERABLE_MODE)) {
		err = bt_br_write_current_iac_lap(false);
		if (err) {
			return err;
		}

		err = bt_br_update_cod(false);
		if (err) {
			return err;
		}

		atomic_clear_bit(bt_dev.flags, BT_DEV_LIMITED_DISCOVERABLE_MODE);
		k_work_cancel_delayable(&bt_br_limited_discoverable_timeout);
	}

	return 0;
}

static int bt_br_write_page_scan_activity(uint16_t interval, uint16_t window)
{
	struct bt_hci_cp_write_page_scan_activity *cp;
	struct net_buf *buf;

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	if (interval < BT_BR_SCAN_INTERVAL_MIN || interval > BT_BR_SCAN_INTERVAL_MAX) {
		return -EINVAL;
	}

	if (window < BT_BR_SCAN_WINDOW_MIN || window > BT_BR_SCAN_WINDOW_MAX) {
		return -EINVAL;
	}

	if (interval < window) {
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->interval = sys_cpu_to_le16(interval);
	cp->window = sys_cpu_to_le16(window);

	return bt_hci_cmd_send_sync(BT_HCI_OP_WRITE_PAGE_SCAN_ACTIVITY, net_buf_take_plain(&buf),
				    NULL);
}

static int bt_br_write_inquiry_scan_activity(uint16_t interval, uint16_t window)
{
	struct bt_hci_cp_write_inquiry_scan_activity *cp;
	struct net_buf *buf;

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	if (interval < BT_BR_SCAN_INTERVAL_MIN || interval > BT_BR_SCAN_INTERVAL_MAX) {
		return -EINVAL;
	}

	if (window < BT_BR_SCAN_WINDOW_MIN || window > BT_BR_SCAN_WINDOW_MAX) {
		return -EINVAL;
	}

	if (interval < window) {
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->interval = sys_cpu_to_le16(interval);
	cp->window = sys_cpu_to_le16(window);

	return bt_hci_cmd_send_sync(BT_HCI_OP_WRITE_INQUIRY_SCAN_ACTIVITY, net_buf_take_plain(&buf),
				    NULL);
}

static int bt_br_write_page_scan_type(uint8_t type)
{
	struct bt_hci_cp_write_page_scan_type *cp;
	struct net_buf *buf;

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	if (type != BT_BR_SCAN_TYPE_STANDARD && type != BT_BR_SCAN_TYPE_INTERLACED) {
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->type = type;

	return bt_hci_cmd_send_sync(BT_HCI_OP_WRITE_PAGE_SCAN_TYPE, net_buf_take_plain(&buf), NULL);
}

static int bt_br_write_inquiry_scan_type(uint8_t type)
{
	struct bt_hci_cp_write_inquiry_scan_type *cp;
	struct net_buf *buf;

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	if (type != BT_BR_SCAN_TYPE_STANDARD && type != BT_BR_SCAN_TYPE_INTERLACED) {
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->type = type;

	return bt_hci_cmd_send_sync(BT_HCI_OP_WRITE_INQUIRY_SCAN_TYPE, net_buf_take_plain(&buf),
				    NULL);
}

int bt_br_page_scan_update_param(const struct bt_br_page_scan_param *param)
{
	int err;

	if (param == NULL) {
		return -EINVAL;
	}

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	if (!BT_FEAT_BREDR(bt_dev.features)) {
		return -ENOTSUP;
	}

	err = bt_br_write_page_scan_activity(param->interval, param->window);
	if (err != 0) {
		LOG_ERR("write page scan activity failed (err %d)", err);
		return err;
	}

	err = bt_br_write_page_scan_type(param->type);
	if (err != 0) {
		LOG_ERR("write page scan type failed (err %d)", err);
		return err;
	}

	return 0;
}

int bt_br_inquiry_scan_update_param(const struct bt_br_inquiry_scan_param *param)
{
	int err;

	if (param == NULL) {
		return -EINVAL;
	}

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	if (!BT_FEAT_BREDR(bt_dev.features)) {
		return -ENOTSUP;
	}

	err = bt_br_write_inquiry_scan_activity(param->interval, param->window);
	if (err != 0) {
		LOG_ERR("write inquiry scan activity failed (err %d)", err);
		return err;
	}

	err = bt_br_write_inquiry_scan_type(param->type);
	if (err != 0) {
		LOG_ERR("write inquiry scan type failed (err %d)", err);
		return err;
	}

	return 0;
}

int bt_br_set_class_of_device(uint32_t cod)
{
	int err;

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	if (!BT_FEAT_BREDR(bt_dev.features)) {
		return -ENOTSUP;
	}

	/* Limited discoverable mode could be set with bt_br_set_discoverable */
	if (cod & BT_COD_MAJOR_SVC_CLASS_LIMITED_DISCOVER) {
		LOG_ERR("Cannot set limited discoverable bit directly in COD");
		return -EINVAL;
	}

	/* If limited discoverable mode is set, then it should be set in COD.
	 * If it is not set, then clear the bit from COD.
	 */
	if (atomic_test_bit(bt_dev.flags, BT_DEV_LIMITED_DISCOVERABLE_MODE)) {
		cod |= BT_COD_MAJOR_SVC_CLASS_LIMITED_DISCOVER;
	} else {
		cod &= ~BT_COD_MAJOR_SVC_CLASS_LIMITED_DISCOVER;
	}

	err = bt_br_write_cod(cod);
	if (err != 0) {
		LOG_ERR("write cod:0x%06x failed (err %d)", cod, err);
		return err;
	}

	return 0;
}

int bt_br_get_class_of_device(uint32_t *cod)
{
	int err;

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	if (!BT_FEAT_BREDR(bt_dev.features)) {
		return -ENOTSUP;
	}

	err = bt_br_read_cod(cod);
	if (err != 0) {
		LOG_ERR("read cod failed (err %d)", err);
		return err;
	}

	return 0;
}

bool bt_br_bond_exists(const bt_addr_t *addr)
{
	struct bt_keys_link_key *key = bt_keys_find_link_key(addr);

	/* if there are any keys stored then device is bonded */
	return key != NULL;
}

static void unpair(const bt_addr_t *addr)
{
	struct bt_conn *conn = bt_conn_lookup_addr_br(addr);
	struct bt_conn_auth_info_cb *listener, *next;

	if (conn) {
		bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		bt_conn_unref(conn);
	}

	bt_keys_link_key_clear_addr(addr);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&bt_auth_info_cbs, listener,
					  next, node) {
		if (listener->br_bond_deleted) {
			listener->br_bond_deleted(addr);
		}
	}
}

static void bt_br_unpair_remote(const struct bt_br_bond_info *info, void *data)
{
	ARG_UNUSED(data);

	unpair(&info->addr);
}

int bt_br_unpair(const bt_addr_t *addr)
{
	if (!addr || bt_addr_eq(addr, BT_ADDR_ANY)) {
		bt_br_foreach_bond(bt_br_unpair_remote, NULL);
	} else {
		unpair(addr);
	}

	return 0;
}

int bt_br_write_local_name(const char *name)
{
	struct net_buf *buf;
	struct bt_hci_write_local_name *name_cp;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	if (net_buf_tailroom(buf) < sizeof(*name_cp)) {
		net_buf_unref(buf);
		return -ENOMEM;
	}

	name_cp = net_buf_add(buf, sizeof(*name_cp));
	strncpy((char *)name_cp->local_name, name, sizeof(name_cp->local_name));

	return bt_hci_cmd_send_sync(BT_HCI_OP_WRITE_LOCAL_NAME, net_buf_take_plain(&buf), NULL);
}

int bt_br_write_eir(const struct bt_data *eir, size_t eir_count, bool fec_required)
{
	struct bt_hci_cp_write_ext_inquiry_response *cp;
	struct net_buf *buf;
	size_t offset = 0;

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	if (!BT_FEAT_BREDR(bt_dev.features)) {
		return -ENOTSUP;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	if (net_buf_tailroom(buf) < sizeof(*cp)) {
		net_buf_unref(buf);
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->fec_required = fec_required ? 0x01 : 0x00;
	(void)memset(cp->eir, 0, sizeof(cp->eir));

	for (size_t i = 0; i < eir_count; i++) {
		if (offset + BT_DATA_SERIALIZED_SIZE(eir[i].data_len) > BT_HCI_EIR_MAX_DATA_LEN) {
			net_buf_unref(buf);
			return -EINVAL;
		}

		offset += bt_data_serialize(&eir[i], &cp->eir[offset]);
	}

	return bt_hci_cmd_send_sync(BT_HCI_OP_WRITE_EXT_INQUIRY_RESPONSE, net_buf_take_plain(&buf),
				    NULL);
}
