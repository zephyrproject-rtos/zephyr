/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/bluetooth.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <fake_hci.h>

#define DT_DRV_COMPAT zephyr_bt_hci_test

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1,
	     "The fake controller needs one zephyr,bt-hci-test node");

/* Large enough for the return parameters of any command that the Host sends */
#define GENERIC_RP_SIZE 64U

/* The connections that the Host can send ACL data packets on */
#define CONN_MAX ((size_t)COND_CODE_1(CONFIG_BT_CONN, (CONFIG_BT_MAX_CONN), (1)))

struct fake_hci_ctlr fake_hci = {
	/* BR/EDR Not Supported and LE Supported (Controller) */
	.features[4] = BIT(5) | BIT(6),
	.commands = {[0 ... 63] = 0xFF},
	.le_acl_len = BT_GAP_DATA_LEN_DEFAULT,
	.le_acl_num = 1U,
};

static const struct fake_hci_cb *test_cb;

/* The ACL data packets from the Host that the Controller has not reported as completed, by
 * connection. An entry without packets is free.
 */
static struct {
	uint16_t handle;
	uint16_t count;
} unreported[CONN_MAX];
static bool acl_held;
static struct k_spinlock acl_lock;

void fake_hci_cb_set(const struct fake_hci_cb *cb)
{
	test_cb = cb;
}

static void host_recv(struct net_buf *buf)
{
	bt_hci_recv(DEVICE_DT_INST_GET(0), buf);
}

/* The entry of a connection, else a free entry, else CONN_MAX. Called with acl_lock held. */
static size_t unreported_find(uint16_t handle)
{
	size_t empty = CONN_MAX;

	for (size_t i = 0U; i < CONN_MAX; i++) {
		if (unreported[i].count == 0U) {
			empty = MIN(empty, i);
			continue;
		}

		if (unreported[i].handle == handle) {
			return i;
		}
	}

	return empty;
}

static void unreported_drop(uint16_t handle)
{
	k_spinlock_key_t key = k_spin_lock(&acl_lock);
	size_t i = unreported_find(handle);

	if (i < CONN_MAX) {
		unreported[i].count = 0U;
	}

	k_spin_unlock(&acl_lock, key);
}

/* Whether buf is a successful HCI_Disconnection_Complete event, and for which connection. With
 * it, the Host takes the unacknowledged packets of the connection as flushed (Core 7.0 Vol 4
 * Part E 4.3).
 */
static bool disconn_complete_get(const struct net_buf *buf, uint16_t *handle)
{
	const struct bt_hci_evt_disconn_complete *evt;
	const struct bt_hci_evt_hdr *hdr;

	if ((buf->len < (1U + sizeof(*hdr) + sizeof(*evt))) || (buf->data[0] != BT_HCI_H4_EVT)) {
		return false;
	}

	hdr = (const void *)&buf->data[1];
	evt = (const void *)&buf->data[1U + sizeof(*hdr)];
	if ((hdr->evt != BT_HCI_EVT_DISCONN_COMPLETE) || (evt->status != BT_HCI_ERR_SUCCESS)) {
		return false;
	}

	*handle = sys_le16_to_cpu(evt->handle);

	return true;
}

void fake_hci_recv(struct net_buf *buf)
{
	uint16_t handle;

	/* The Controller forgets the packets that the Host takes as flushed with the event, then
	 * passes the event on. On a cooperative thread, which the test threads are, no other
	 * thread comes in between to report one of those packets or to send another one.
	 */
	if (disconn_complete_get(buf, &handle)) {
		unreported_drop(handle);
	}

	host_recv(buf);

	/* The Host's RX thread runs at a higher priority than the test thread */
	k_yield();
}

struct net_buf *fake_hci_evt(uint8_t evt, uint8_t len)
{
	struct bt_hci_evt_hdr *hdr;
	struct net_buf *buf;

	buf = bt_buf_get_evt(evt, false, K_FOREVER);
	hdr = net_buf_add(buf, sizeof(*hdr));
	hdr->evt = evt;
	hdr->len = len;

	return buf;
}

struct net_buf *fake_hci_le_meta_evt(uint8_t subevent, uint8_t len)
{
	struct bt_hci_evt_le_meta_event *meta;
	struct net_buf *buf;

	zassert_true(len <= UINT8_MAX - sizeof(*meta), "Event too long");

	buf = fake_hci_evt(BT_HCI_EVT_LE_META_EVENT, sizeof(*meta) + len);
	meta = net_buf_add(buf, sizeof(*meta));
	meta->subevent = subevent;

	return buf;
}

struct net_buf *fake_hci_cmd_complete(uint16_t opcode, uint8_t len)
{
	struct bt_hci_evt_cmd_complete *cc;
	struct net_buf *buf;

	zassert_true(len <= UINT8_MAX - sizeof(*cc), "Event too long");

	buf = fake_hci_evt(BT_HCI_EVT_CMD_COMPLETE, sizeof(*cc) + len);
	cc = net_buf_add(buf, sizeof(*cc));
	cc->ncmd = 1U;
	cc->opcode = sys_cpu_to_le16(opcode);

	return buf;
}

void fake_hci_le_conn_complete(uint16_t handle, uint8_t role, const bt_addr_le_t *peer)
{
	struct bt_hci_evt_le_conn_complete *cc;
	struct net_buf *buf;

	buf = fake_hci_le_meta_evt(BT_HCI_EVT_LE_CONN_COMPLETE, sizeof(*cc));
	cc = net_buf_add(buf, sizeof(*cc));
	(void)memset(cc, 0, sizeof(*cc));
	cc->status = BT_HCI_ERR_SUCCESS;
	cc->handle = sys_cpu_to_le16(handle);
	cc->role = role;
	bt_addr_le_copy(&cc->peer_addr, peer);
	cc->interval = sys_cpu_to_le16(BT_GAP_INIT_CONN_INT_MIN);
	cc->supv_timeout = sys_cpu_to_le16(BT_GAP_MS_TO_CONN_TIMEOUT(4000U));

	fake_hci_recv(buf);
}

void fake_hci_disconn_complete(uint16_t handle, uint8_t reason)
{
	struct bt_hci_evt_disconn_complete *dc;
	struct net_buf *buf;

	buf = fake_hci_evt(BT_HCI_EVT_DISCONN_COMPLETE, sizeof(*dc));
	dc = net_buf_add(buf, sizeof(*dc));
	dc->status = BT_HCI_ERR_SUCCESS;
	dc->handle = sys_cpu_to_le16(handle);
	dc->reason = reason;

	fake_hci_recv(buf);
}

void fake_hci_cmd_status(uint16_t opcode, uint8_t status)
{
	struct bt_hci_evt_cmd_status *cs;
	struct net_buf *buf;

	buf = fake_hci_evt(BT_HCI_EVT_CMD_STATUS, sizeof(*cs));
	cs = net_buf_add(buf, sizeof(*cs));
	cs->status = status;
	cs->ncmd = 1U;
	cs->opcode = sys_cpu_to_le16(opcode);

	host_recv(buf);
}

/* Report one packet of a connection as completed, a held one only with held_too. Returns
 * whether there was one.
 *
 * The event is allocated before the packet is taken, since the allocation can wait. From taking
 * the packet until the Host has counted it, a cooperative thread, which the completion thread
 * and the test threads are, lets no flush at disconnection come in between.
 */
static bool completed_send(uint16_t handle, bool held_too)
{
	struct bt_hci_evt_num_completed_packets *evt;
	struct bt_hci_handle_count *hc;
	k_spinlock_key_t key;
	struct net_buf *buf;
	bool taken = false;
	size_t i;

	buf = fake_hci_evt(BT_HCI_EVT_NUM_COMPLETED_PACKETS, sizeof(*evt) + sizeof(*hc));
	evt = net_buf_add(buf, sizeof(*evt));
	evt->num_handles = 1U;
	hc = net_buf_add(buf, sizeof(*hc));
	hc->handle = sys_cpu_to_le16(handle);
	hc->count = sys_cpu_to_le16(1U);

	key = k_spin_lock(&acl_lock);
	i = unreported_find(handle);
	if ((i < CONN_MAX) && (unreported[i].count > 0U) && (held_too || !acl_held)) {
		unreported[i].count--;
		taken = true;
	}
	k_spin_unlock(&acl_lock, key);

	if (taken) {
		host_recv(buf);
	} else {
		net_buf_unref(buf);
	}

	return taken;
}

/* Report the packets that are not held as completed */
static void completed_send_all(void)
{
	for (size_t i = 0U; i < CONN_MAX; i++) {
		uint16_t handle;
		bool pending;

		do {
			k_spinlock_key_t key = k_spin_lock(&acl_lock);

			handle = unreported[i].handle;
			pending = (unreported[i].count > 0U) && !acl_held;
			k_spin_unlock(&acl_lock, key);

			if (pending) {
				pending = completed_send(handle, false);
			}
		} while (pending);
	}
}

static K_SEM_DEFINE(completed_sem, 0, 1);

/* The completions come from a thread of their own, as from the receive context of a Controller's
 * driver. From the system work queue, the Host's TX notification work queue by default, the Host
 * would run the TX callbacks from within the event, which holds the one buffer that Command
 * Complete and Command Status events share, and a callback that sends a command would wait for
 * that buffer.
 */
static void completed_thread(void *p1, void *p2, void *p3)
{
	ARGS_UNUSED(p1, p2, p3);

	while (true) {
		if (k_sem_take(&completed_sem, K_FOREVER) == 0) {
			completed_send_all();
		}
	}
}

K_THREAD_DEFINE(fake_hci_completed, CONFIG_BT_RX_STACK_SIZE, completed_thread, NULL, NULL, NULL,
		K_PRIO_COOP(CONFIG_NUM_COOP_PRIORITIES - 1), 0, 0);

void fake_hci_acl_hold(void)
{
	k_spinlock_key_t key = k_spin_lock(&acl_lock);

	acl_held = true;
	k_spin_unlock(&acl_lock, key);
}

void fake_hci_acl_release(void)
{
	k_spinlock_key_t key = k_spin_lock(&acl_lock);

	acl_held = false;
	k_spin_unlock(&acl_lock, key);

	completed_send_all();
}

void fake_hci_acl_complete(uint16_t handle, uint16_t count)
{
	for (uint16_t i = 0U; i < count; i++) {
		zassert_true(completed_send(handle, true),
			     "Only %u of %u packets held on handle %u", i, count, handle);
	}
}

static struct net_buf *read_local_features(uint16_t opcode)
{
	struct bt_hci_rp_read_local_features *rp;
	struct net_buf *buf;

	buf = fake_hci_cmd_complete(opcode, sizeof(*rp));
	rp = net_buf_add(buf, sizeof(*rp));
	rp->status = BT_HCI_ERR_SUCCESS;
	(void)memcpy(rp->features, fake_hci.features, sizeof(rp->features));

	return buf;
}

static struct net_buf *read_supported_commands(uint16_t opcode)
{
	struct bt_hci_rp_read_supported_commands *rp;
	struct net_buf *buf;

	buf = fake_hci_cmd_complete(opcode, sizeof(*rp));
	rp = net_buf_add(buf, sizeof(*rp));
	rp->status = BT_HCI_ERR_SUCCESS;
	(void)memcpy(rp->commands, fake_hci.commands, sizeof(rp->commands));

	return buf;
}

static struct net_buf *read_bd_addr(uint16_t opcode)
{
	struct bt_hci_rp_read_bd_addr *rp;
	struct net_buf *buf;

	buf = fake_hci_cmd_complete(opcode, sizeof(*rp));
	rp = net_buf_add(buf, sizeof(*rp));
	rp->status = BT_HCI_ERR_SUCCESS;
	bt_addr_copy(&rp->bdaddr, &fake_hci.bd_addr);

	return buf;
}

static struct net_buf *le_read_local_features(uint16_t opcode)
{
	struct bt_hci_rp_le_read_local_features *rp;
	struct net_buf *buf;

	buf = fake_hci_cmd_complete(opcode, sizeof(*rp));
	rp = net_buf_add(buf, sizeof(*rp));
	rp->status = BT_HCI_ERR_SUCCESS;
	(void)memcpy(rp->features, fake_hci.le_features, sizeof(rp->features));

	return buf;
}

static struct net_buf *le_read_buffer_size(uint16_t opcode)
{
	struct bt_hci_rp_le_read_buffer_size *rp;
	struct net_buf *buf;

	buf = fake_hci_cmd_complete(opcode, sizeof(*rp));
	rp = net_buf_add(buf, sizeof(*rp));
	rp->status = BT_HCI_ERR_SUCCESS;
	rp->le_max_len = sys_cpu_to_le16(fake_hci.le_acl_len);
	rp->le_max_num = fake_hci.le_acl_num;

	return buf;
}

static struct net_buf *le_read_supp_states(uint16_t opcode)
{
	struct bt_hci_rp_le_read_supp_states *rp;
	struct net_buf *buf;

	buf = fake_hci_cmd_complete(opcode, sizeof(*rp));
	rp = net_buf_add(buf, sizeof(*rp));
	rp->status = BT_HCI_ERR_SUCCESS;
	(void)memset(rp->le_states, 0xFF, sizeof(rp->le_states));

	return buf;
}

static struct net_buf *le_read_max_adv_data_len(uint16_t opcode)
{
	struct bt_hci_rp_le_read_max_adv_data_len *rp;
	struct net_buf *buf;

	buf = fake_hci_cmd_complete(opcode, sizeof(*rp));
	rp = net_buf_add(buf, sizeof(*rp));
	rp->status = BT_HCI_ERR_SUCCESS;
	rp->max_adv_data_len = sys_cpu_to_le16(BT_GAP_ADV_MAX_EXT_ADV_DATA_LEN);

	return buf;
}

static struct net_buf *generic_success(uint16_t opcode)
{
	struct bt_hci_evt_cc_status *rp;
	struct net_buf *buf;

	buf = fake_hci_cmd_complete(opcode, GENERIC_RP_SIZE);
	rp = net_buf_add(buf, GENERIC_RP_SIZE);
	(void)memset(rp, 0, GENERIC_RP_SIZE);
	rp->status = BT_HCI_ERR_SUCCESS;

	return buf;
}

static void cmd_handle(uint16_t opcode)
{
	struct net_buf *buf;

	switch (opcode) {
	case BT_HCI_OP_HOST_NUM_COMPLETED_PACKETS:
		/* Has no response */
		return;
	case BT_HCI_OP_READ_LOCAL_FEATURES:
		buf = read_local_features(opcode);
		break;
	case BT_HCI_OP_READ_SUPPORTED_COMMANDS:
		buf = read_supported_commands(opcode);
		break;
	case BT_HCI_OP_READ_BD_ADDR:
		buf = read_bd_addr(opcode);
		break;
	case BT_HCI_OP_LE_READ_LOCAL_FEATURES:
		buf = le_read_local_features(opcode);
		break;
	case BT_HCI_OP_LE_READ_BUFFER_SIZE:
		buf = le_read_buffer_size(opcode);
		break;
	case BT_HCI_OP_LE_READ_SUPP_STATES:
		buf = le_read_supp_states(opcode);
		break;
	case BT_HCI_OP_LE_READ_MAX_ADV_DATA_LEN:
		buf = le_read_max_adv_data_len(opcode);
		break;
	default:
		buf = generic_success(opcode);
		break;
	}

	host_recv(buf);
}

static int driver_open(const struct device *dev)
{
	ARG_UNUSED(dev);

	return 0;
}

/* The Controller drops what it holds when the Host closes the driver */
static int driver_close(const struct device *dev)
{
	k_spinlock_key_t key;

	ARG_UNUSED(dev);

	key = k_spin_lock(&acl_lock);
	(void)memset(unreported, 0, sizeof(unreported));
	acl_held = false;
	k_spin_unlock(&acl_lock, key);

	return 0;
}

static void cmd_recv(struct net_buf *buf)
{
	struct bt_hci_cmd_hdr *hdr;
	uint16_t opcode;

	hdr = net_buf_pull_mem(buf, sizeof(*hdr));
	opcode = sys_le16_to_cpu(hdr->opcode);

	if ((test_cb == NULL) || (test_cb->cmd == NULL) || !test_cb->cmd(opcode, buf)) {
		cmd_handle(opcode);
	}
}

static void acl_recv(struct net_buf *buf)
{
	struct bt_hci_acl_hdr *hdr;
	k_spinlock_key_t key;
	uint16_t handle;
	uint8_t pb;
	size_t i;

	hdr = net_buf_pull_mem(buf, sizeof(*hdr));
	zassert_equal(sys_le16_to_cpu(hdr->len), buf->len, "ACL data length %u in %u bytes",
		      sys_le16_to_cpu(hdr->len), buf->len);
	handle = sys_le16_to_cpu(hdr->handle);
	pb = bt_acl_flags_pb(bt_acl_flags(handle));
	handle = bt_acl_handle(handle);

	/* Counted before the callback, from which a Disconnection Complete event flushes it */
	key = k_spin_lock(&acl_lock);
	i = unreported_find(handle);
	if (i < CONN_MAX) {
		unreported[i].handle = handle;
		unreported[i].count++;
	}
	k_spin_unlock(&acl_lock, key);

	zassert_true(i < CONN_MAX, "ACL data on more than %zu connections", CONN_MAX);

	if ((test_cb != NULL) && (test_cb->acl != NULL)) {
		test_cb->acl(handle, pb, buf);
	}

	/* The completion thread reports nothing while the completions are held */
	k_sem_give(&completed_sem);
}

static int driver_send(const struct device *dev, struct net_buf *buf)
{
	uint8_t type;

	ARG_UNUSED(dev);

	type = net_buf_pull_u8(buf);
	if (type == BT_HCI_H4_CMD) {
		cmd_recv(buf);
	} else {
		zassert_equal(type, BT_HCI_H4_ACL, "Unexpected packet type %u", type);
		acl_recv(buf);
	}

	net_buf_unref(buf);

	return 0;
}

static DEVICE_API(bt_hci, driver_api) = {
	.open = driver_open,
	.close = driver_close,
	.send = driver_send,
};

static struct bt_hci_driver_data driver_data;
static const struct bt_hci_driver_config driver_config = BT_DT_HCI_DRIVER_CONFIG_INST_GET(0);

DEVICE_DT_INST_DEFINE(0, NULL, NULL, &driver_data, &driver_config, POST_KERNEL,
		      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &driver_api);
