/* hci_core.c - HCI core Bluetooth handling */

/*
 * Copyright (c) 2017-2025 Nordic Semiconductor ASA
 * Copyright (c) 2015-2016 Intel Corporation
 * Copyright 2025 NXP
 * Copyright (c) 2025 Xiaomi Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/direction.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_pkt.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/hci_vs.h>
#include <zephyr/bluetooth/testing.h>
#include <zephyr/debug/stack.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/bluetooth.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/thread.h>
#include <zephyr/kernel/thread_stack.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/slist.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/clock.h>
#include <zephyr/toolchain.h>

#include "addr_internal.h"
#include "adv.h"
#include "att_internal.h"
#include "classic/br.h"
#include "common/hci_common_internal.h"
#include "common/bt_str.h"
#include "common/rpa.h"
#include "common/assert.h"
#include "conn_internal.h"
#include "crypto.h"
#include "ecc.h"
#include "future.h"
#include "gatt_internal.h"
#include "hci_cmd_op.h"
#include "hci_core.h"
#include "id.h"
#include "iso_internal.h"
#include "keys.h"
#include "l2cap_internal.h"
#include "monitor.h"
#include "scan.h"
#include "settings.h"
#include "smp.h"

#if defined(CONFIG_BT_CLASSIC)
#include "classic/sco_internal.h"
#endif

#if defined(CONFIG_BT_DF)
#include "direction_internal.h"
#endif /* CONFIG_BT_DF */

#define LOG_LEVEL CONFIG_BT_HCI_CORE_LOG_LEVEL
LOG_MODULE_REGISTER(bt_hci_core);

#if DT_HAS_CHOSEN(zephyr_bt_hci)
#define BT_HCI_NODE   DT_CHOSEN(zephyr_bt_hci)
#define BT_HCI_DEV    DEVICE_DT_GET(BT_HCI_NODE)
#define BT_HCI_BUS    BT_DT_HCI_BUS_GET(BT_HCI_NODE)
#define BT_HCI_NAME   BT_DT_HCI_NAME_GET(BT_HCI_NODE)
#define BT_HCI_QUIRKS BT_DT_HCI_QUIRKS_GET(BT_HCI_NODE)
#else
/* The zephyr,bt-hci chosen property is mandatory, except for unit tests */
BUILD_ASSERT(IS_ENABLED(CONFIG_ZTEST), "Missing DT chosen property for HCI");
#define BT_HCI_DEV    NULL
#define BT_HCI_BUS    0
#define BT_HCI_NAME   ""
#define BT_HCI_QUIRKS 0
#endif

/* These checks are added to warn if the number of ACL or ISO packets in Controller is not equal to
 * the number of bt_conn_tx contexts allocated by Host. The inequality of these two values can lead
 * to inefficient resources usage either on Host's or Controller's side.
 */
#define CHECK_NUM_OF_ACL_PKTS(_num) \
	do { \
		if (CONFIG_BT_BUF_ACL_TX_COUNT != (_num)) { \
			LOG_WRN("Num of Controller's ACL packets != ACL bt_conn_tx contexts" \
				" (%u != %u)", (_num), CONFIG_BT_BUF_ACL_TX_COUNT); \
		} \
	} while (0)

#define CHECK_NUM_OF_ISO_PKTS(_num) \
	do { \
		if (CONFIG_BT_ISO_TX_BUF_COUNT != (_num)) { \
			LOG_WRN("Num of Controller's ISO packets != ISO bt_conn_tx contexts" \
				"(%u != %u)", (_num), CONFIG_BT_ISO_TX_BUF_COUNT); \
		} \
	} while (0)

void bt_tx_irq_raise(void);

/* Stacks for the threads */
static void rx_work_handler(struct k_work *work);
static K_WORK_DEFINE(rx_work, rx_work_handler);
/* General purpose Bluetooth workqueue. It processes incoming low priority HCI
 * packets (high priority events are handled synchronously in the context of the
 * bt_recv() caller) as well as the host's internal delayed and immediate work
 * items, keeping them off the shared system workqueue.
 */
static struct k_work_q bt_workq;
static K_KERNEL_STACK_DEFINE(rx_thread_stack, CONFIG_BT_RX_STACK_SIZE);

/* The Host relies on the cooperative priority of its threads for mutual
 * exclusion, which K_PRIO_COOP() gives only below CONFIG_NUM_COOP_PRIORITIES.
 * This check and the one in conn.c go away once the Host no longer relies
 * on cooperative scheduling, see
 * https://github.com/zephyrproject-rtos/zephyr/issues/116316
 */
BUILD_ASSERT(CONFIG_BT_RX_PRIO < CONFIG_NUM_COOP_PRIORITIES,
	     "The Bluetooth RX workqueue needs a cooperative priority");

bool bt_is_work_thread(void)
{
	return k_current_get() == bt_workq.thread_id;
}

int bt_work_submit(struct k_work *work)
{
	return k_work_submit_to_queue(&bt_workq, work);
}

int bt_work_schedule(struct k_work_delayable *work, k_timeout_t delay)
{
	return k_work_schedule_for_queue(&bt_workq, work, delay);
}

int bt_work_reschedule(struct k_work_delayable *work, k_timeout_t delay)
{
	return k_work_reschedule_for_queue(&bt_workq, work, delay);
}

static void bt_workq_start(void)
{
	static bool bt_workq_started;

	if (bt_workq_started) {
		return;
	}

	k_work_queue_init(&bt_workq);
	k_work_queue_start(&bt_workq, rx_thread_stack, CONFIG_BT_RX_STACK_SIZE,
			   K_PRIO_COOP(CONFIG_BT_RX_PRIO), NULL);
	k_thread_name_set(bt_workq.thread_id, "BT RX WQ");

	bt_workq_started = true;
}

static void init_work(struct k_work *work);

struct bt_dev bt_dev = {
	.init          = Z_WORK_INITIALIZER(init_work),
#if defined(CONFIG_BT_PRIVACY)
	.rpa_timeout   = CONFIG_BT_RPA_TIMEOUT,
	.rpa_update_timeout = CONFIG_BT_RPA_TIMEOUT,
#endif
#if defined(CONFIG_BT_DEVICE_APPEARANCE_DYNAMIC)
	.appearance = CONFIG_BT_DEVICE_APPEARANCE,
#endif
	.hci = BT_HCI_DEV,
	.lock = Z_MUTEX_INITIALIZER(bt_dev.lock),
};

void bt_dev_lock(void)
{
	__maybe_unused int err = k_mutex_lock(&bt_dev.lock, K_FOREVER);

	__ASSERT(err == 0, "failed to lock the host lock (err %d)", err);
}

void bt_dev_unlock(void)
{
	__maybe_unused int err;

	/* k_mutex_unlock() skips its owner check with CONFIG_NO_RUNTIME_CHECKS */
	BT_DEV_LOCK_ASSERT();

	err = k_mutex_unlock(&bt_dev.lock);

	__ASSERT(err == 0, "failed to unlock the host lock (err %d)", err);
}

static bt_ready_cb_t ready_cb;

#if defined(CONFIG_BT_HCI_VS_EVT_USER)
static bt_hci_vnd_evt_cb_t *hci_vnd_evt_cb;
#endif /* CONFIG_BT_HCI_VS_EVT_USER */

/* An ACL packet on the RX queue, with the start of the PDU in it */
struct queued_acl {
	uint8_t h4_type;
	struct bt_hci_acl_hdr acl;
	struct bt_l2cap_hdr l2cap;
	uint8_t att_op;
} __packed;

/* In place of BT_HCI_H4_ACL: a packet of the same connection was dropped before it */
#define H4_ACL_AFTER_LOSS 0xff

/* What bt_dev.rx_discard holds for a handle, which can be 0 */
#define RX_DISCARD(_handle) ((uint16_t)(BIT(15) | (_handle)))

static bool is_queued_acl(const struct net_buf *buf)
{
	return (buf->data[0] == BT_HCI_H4_ACL || buf->data[0] == H4_ACL_AFTER_LOSS) &&
	       buf->len >= offsetof(struct queued_acl, l2cap);
}

static uint16_t queued_acl_handle(const struct net_buf *buf)
{
	const struct queued_acl *pkt = (const void *)buf->data;

	return bt_acl_handle(sys_le16_to_cpu(pkt->acl.handle));
}

static bool queued_acl_is_start(const struct net_buf *buf)
{
	const struct queued_acl *pkt = (const void *)buf->data;

	return bt_acl_flags(sys_le16_to_cpu(pkt->acl.handle)) != BT_ACL_CONT;
}

/* Whether an ATT command or notification starts with the packet. On the Unenhanced ATT
 * bearer these are unreliable, see Core 7.0 Vol 3 Part F 3.3.2.
 */
static bool queued_acl_is_unreliable(const struct net_buf *buf)
{
	const struct queued_acl *pkt = (const void *)buf->data;

	return buf->len >= sizeof(*pkt) && pkt->h4_type == BT_HCI_H4_ACL &&
	       queued_acl_is_start(buf) &&
	       sys_le16_to_cpu(pkt->l2cap.cid) == BT_L2CAP_CID_ATT &&
	       ((pkt->att_op & BIT(6)) != 0U || pkt->att_op == BT_ATT_OP_NOTIFY ||
		pkt->att_op == BT_ATT_OP_NOTIFY_MULT);
}

static void rx_queue_drop(struct net_buf *buf, sys_slist_t *dropped)
{
	(void)sys_slist_find_and_remove(&bt_dev.rx_queue, &buf->node);
	sys_slist_append(dropped, &buf->node);
}

/* Drop data of the connection with the most ACL packets on the RX queue: the oldest
 * unreliable PDU, with all its fragments that are there, or else, with can_end, the oldest
 * packet. The next one is marked then, for hci_acl() to end the connection.
 */
static void rx_queue_drop_acl(sys_slist_t *dropped, bool can_end)
{
	struct net_buf *oldest = NULL;
	struct net_buf *buf, *other;
	bool is_unreliable = false;
	uint16_t handle = 0U;
	size_t most = 0U;

	SYS_SLIST_FOR_EACH_CONTAINER(&bt_dev.rx_queue, buf, node) {
		size_t count = 0U;

		if (!is_queued_acl(buf) || (most > 0U && queued_acl_handle(buf) == handle)) {
			continue;
		}

		SYS_SLIST_FOR_EACH_CONTAINER(&bt_dev.rx_queue, other, node) {
			if (is_queued_acl(other) &&
			    queued_acl_handle(other) == queued_acl_handle(buf)) {
				count++;
			}
		}

		if (count > most) {
			most = count;
			handle = queued_acl_handle(buf);
		}
	}

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&bt_dev.rx_queue, buf, other, node) {
		if (!is_queued_acl(buf) || queued_acl_handle(buf) != handle) {
			continue;
		}

		if (queued_acl_is_start(buf)) {
			if (is_unreliable) {
				return;
			}

			is_unreliable = queued_acl_is_unreliable(buf);
		}

		if (is_unreliable) {
			rx_queue_drop(buf, dropped);
		}
	}

	if (is_unreliable) {
		/* Some of its fragments may still be with the driver */
		bt_dev.rx_discard = RX_DISCARD(handle);
		return;
	}

	if (!can_end) {
		return;
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&bt_dev.rx_queue, buf, node) {
		if (!is_queued_acl(buf) || queued_acl_handle(buf) != handle) {
			continue;
		}

		if (oldest != NULL) {
			buf->data[0] = H4_ACL_AFTER_LOSS;
			rx_queue_drop(oldest, dropped);
			return;
		}

		oldest = buf;
	}
}

static bool drv_quirk_no_flow_control(void)
{
	return ((BT_HCI_QUIRKS & BT_HCI_QUIRK_NO_FLOW_CONTROL) != 0);
}

/* Whether the controller sends only as many ACL packets as the Host has reported to have
 * buffers for
 */
static bool acl_flow_control_in_effect(void)
{
	return IS_ENABLED(CONFIG_BT_HCI_ACL_FLOW_CONTROL) && !drv_quirk_no_flow_control() &&
	       bt_dev_cmd_supported(BT_DEV_CMD_SET_CTL_TO_HOST_FLOW);
}

/* Drop the oldest advertising report on the RX queue. These may be missed at any time. One
 * in a discardable buffer does not make room, as the driver does not wait for such a buffer.
 */
static void rx_queue_drop_report(sys_slist_t *dropped)
{
	struct net_buf *buf;

	SYS_SLIST_FOR_EACH_CONTAINER(&bt_dev.rx_queue, buf, node) {
		const struct bt_hci_evt_hdr *hdr = (const void *)&buf->data[1];

		if (buf->data[0] != BT_HCI_H4_EVT || hdr->evt != BT_HCI_EVT_LE_META_EVENT ||
		    bt_buf_is_discardable(buf)) {
			continue;
		}

		/* The subevent code, which bt_recv() has checked to be there */
		switch (buf->data[1 + sizeof(*hdr)]) {
		case BT_HCI_EVT_LE_EXT_ADVERTISING_REPORT:
			atomic_set_bit(bt_dev.flags, BT_DEV_ADV_REPORTS_LOST);
			__fallthrough;
		case BT_HCI_EVT_LE_ADVERTISING_REPORT:
		case BT_HCI_EVT_LE_DIRECT_ADV_REPORT:
			rx_queue_drop(buf, dropped);
			return;
		default:
			break;
		}
	}
}

void bt_hci_rx_make_room(bool is_waiting)
{
	/* Without the option for the flow control, events and ACL data share their buffers */
	const bool shared = !IS_ENABLED(CONFIG_BT_HCI_ACL_FLOW_CONTROL);
	const bool evt = atomic_get(&bt_dev.rx_needs_evt) > 0;
	const bool acl = atomic_get(&bt_dev.rx_needs_acl) > 0;
	k_spinlock_key_t key;
	sys_slist_t dropped;
	sys_snode_t *node;

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_RX_BLOCKED)) {
		return;
	}

	sys_slist_init(&dropped);

	key = k_spin_lock(&bt_dev.rx_lock);

	if (IS_ENABLED(CONFIG_BT_OBSERVER) && (evt || (shared && acl))) {
		rx_queue_drop_report(&dropped);
	}

	/* With the flow control in effect, the controller would not get the credit of a dropped
	 * packet back
	 */
	if (IS_ENABLED(CONFIG_BT_CONN) && sys_slist_is_empty(&dropped) &&
	    (acl || (shared && evt)) && !acl_flow_control_in_effect()) {
		rx_queue_drop_acl(&dropped, is_waiting);
	}

	k_spin_unlock(&bt_dev.rx_lock, key);

	for (node = sys_slist_get(&dropped); node != NULL; node = sys_slist_get(&dropped)) {
		(void)atomic_inc(&bt_dev.rx_dropped);
		net_buf_unref(CONTAINER_OF(node, struct net_buf, node));
	}
}

/* How often a thread that waits for the controller calls ctlr_wait_check(). A controller
 * whose responses do not come through the thread that waits for receive buffers has
 * responded long before that.
 */
#define CTLR_WAIT_PERIOD K_MSEC(100)

/* Whether the Bluetooth workqueue goes on only after the current thread does */
static bool rx_waits_for_current(void)
{
	return bt_is_work_thread() || k_current_get() == atomic_ptr_get(&bt_dev.rx_waits_for);
}

/* The current thread still waits. If that is for the controller, and keeps the RX queue
 * from being handled, packets are dropped as the driver needs their buffers. A command
 * that the controller has, or the next one that it has not allowed yet, holds ncmd_sem.
 */
static void ctlr_wait_check(bool *is_blocked)
{
	if (rx_waits_for_current() && k_sem_count_get(&bt_dev.ncmd_sem) == 0U) {
		*is_blocked = true;
		atomic_set_bit(bt_dev.flags, BT_DEV_RX_BLOCKED);
		bt_hci_rx_make_room(true);
	}
}

static void ctlr_wait_end(bool is_blocked)
{
	atomic_val_t dropped;

	if (!is_blocked) {
		return;
	}

	atomic_clear_bit(bt_dev.flags, BT_DEV_RX_BLOCKED);
	dropped = atomic_clear(&bt_dev.rx_dropped);
	if (dropped != 0) {
		LOG_WRN("Dropped %ld received packets to get a response", dropped);
	}
}

/* Like k_sem_take(), for a semaphore that is given when the controller responds */
static int ctlr_sem_take(struct k_sem *sem, k_timeout_t timeout)
{
	const k_timepoint_t end = sys_timepoint_calc(timeout);
	bool is_blocked = false;
	int err;

	err = k_sem_take(sem, K_TIMEOUT_EQ(timeout, K_NO_WAIT) ? K_NO_WAIT : CTLR_WAIT_PERIOD);
	while (err != 0 && !sys_timepoint_expired(end)) {
		ctlr_wait_check(&is_blocked);
		err = k_sem_take(sem, CTLR_WAIT_PERIOD);
	}

	ctlr_wait_end(is_blocked);

	return err;
}

struct cmd_data {
	/** HCI status of the command completion */
	uint8_t  status;

	/** Errno of a command that completed without a response, otherwise 0 */
	uint8_t  err;

	/** The command OpCode that the buffer contains */
	uint16_t opcode;

	/** The state to update when command completes with success. */
	struct bt_hci_cmd_state_set *state;

	/** Used by bt_hci_cmd_send_sync. */
	struct k_sem *sync;

#if defined(CONFIG_BT_CONN)
	/** Asynchronous operation that the buffer was encoded for, if any */
	struct bt_hci_cmd_op *op;
#endif /* CONFIG_BT_CONN */
};

static struct cmd_data cmd_data[BT_BUF_CMD_TX_COUNT];

#define cmd(buf) (&cmd_data[net_buf_id(buf)])
#define acl(buf) ((struct bt_conn_rx *)net_buf_user_data(buf))

#if defined(CONFIG_BT_CONN)
/* Whether asynchronous commands wait for a command buffer */
static bool cmd_ops_queued(void)
{
	return !sys_slist_is_empty(&bt_dev.cmd_op_queue);
}

/* Record that a command buffer carries no asynchronous operation */
static void cmd_op_clear(struct net_buf *buf)
{
	cmd(buf)->op = NULL;
}
#else
static bool cmd_ops_queued(void)
{
	return false;
}

static void cmd_op_clear(struct net_buf *buf)
{
	ARG_UNUSED(buf);
}
#endif /* CONFIG_BT_CONN */

static bool drv_quirk_no_reset(void)
{
	return ((BT_HCI_QUIRKS & BT_HCI_QUIRK_NO_RESET) != 0);
}

bool bt_drv_quirk_no_auto_dle(void)
{
	return ((BT_HCI_QUIRKS & BT_HCI_QUIRK_NO_AUTO_DLE) != 0);
}

void bt_hci_cmd_state_set_init(struct net_buf *buf,
			       struct bt_hci_cmd_state_set *state,
			       atomic_t *target, int bit, bool val)
{
	state->target = target;
	state->bit = bit;
	state->val = val;
	state->gen = NULL;
	cmd(buf)->state = state;
}

/* The command deadline. HCI matches a response to its command by position, so
 * a command that gets no response, or a command queue that the controller no
 * longer lets advance, cannot be skipped. When the deadline expires,
 * cmd_deadline_expired() fails the waiting commands and, unless no command
 * was sent, gives up on the controller. The timer runs while
 * the command path has work, is restarted whenever that work makes progress,
 * and expires in interrupt context, as the threads that could otherwise
 * handle the expiry may be the ones that wait for commands.
 */
static void cmd_deadline_expired(struct k_timer *timer);
static K_TIMER_DEFINE(cmd_deadline, cmd_deadline_expired, NULL);

/* The deadline is running, or it has expired and its handler has not finished
 * yet. The remaining time of the timer cannot tell the second case from a
 * stopped timer, as both read zero, and new work must not restart the
 * deadline in the second case. Protected by cmd_lock.
 */
static bool cmd_deadline_active;

/* The controller accepts another command: the latest Num_HCI_Command_Packets
 * that it sent, in any Command Complete or Command Status event, was not zero.
 * Before the first such event this is assumed to be true, unless
 * CONFIG_BT_WAIT_NOP makes the Host wait for that event, see bt_enable().
 * Protected by cmd_lock.
 */
static bool cmd_allowed;

/* Whether there is work for the command path. Called with cmd_lock held. */
static bool cmd_work_pending(void)
{
	if (cmd_ops_queued()) {
		return true;
	}

	return bt_dev.sent_cmd != NULL || !sys_slist_is_empty(&bt_dev.cmd_tx_queue);
}

/* Called with cmd_lock held, after the command path has made progress. An
 * expiry that is already running is not waited for: cmd_deadline_expired()
 * detects that the deadline has been restarted or stopped, and returns.
 */
static void cmd_deadline_restart(void)
{
	cmd_deadline_active = cmd_work_pending();

	if (cmd_deadline_active) {
		k_timer_start(&cmd_deadline, HCI_CMD_TIMEOUT, K_NO_WAIT);
	} else {
		k_timer_stop(&cmd_deadline);
	}
}

/* Called with cmd_lock held, when work was added. Added work is not progress,
 * so a deadline that is already running is not restarted.
 */
static void cmd_deadline_start(void)
{
	if (!cmd_deadline_active) {
		cmd_deadline_active = true;
		k_timer_start(&cmd_deadline, HCI_CMD_TIMEOUT, K_NO_WAIT);
	}
}

/* HCI command buffers. Derive the needed size from both Command and Event
 * buffer length since the buffer is also used for the response event i.e
 * command complete or command status.
 */
#define CMD_BUF_SIZE MAX(BT_BUF_EVT_RX_SIZE, BT_BUF_CMD_TX_SIZE)
#if defined(CONFIG_BT_CONN)
/* A freed command buffer that is kept for the queued asynchronous commands
 * instead of going back to the pool. Protected by cmd_lock.
 */
static struct net_buf *cmd_op_buf;

static void hci_cmd_pool_destroy(struct net_buf *buf)
{
	/* The last buffer freed while operations were waiting was kept for
	 * them, so the next one goes back to the pool. Protected by cmd_lock.
	 */
	static bool cmd_op_buf_was_kept;
	k_spinlock_key_t key;
	bool kept = false;

	/* If an operation is waiting for a buffer, keep this one for it.
	 * Otherwise the pool would give it directly to a thread blocked in
	 * bt_hci_cmd_alloc(), and a steady stream of such threads would
	 * starve the operations, which never block on the pool. Every other
	 * buffer still goes back to the pool, or a steady stream of
	 * operations would starve those threads. The buffer is reinitialized
	 * before it is stored in cmd_op_buf, where others can find it.
	 */
	key = k_spin_lock(&bt_dev.cmd_lock);
	if (!sys_slist_is_empty(&bt_dev.cmd_op_queue)) {
		if (cmd_op_buf == NULL && !cmd_op_buf_was_kept) {
			cmd_op_buf = net_buf_reuse(&buf);
			kept = true;
		}

		cmd_op_buf_was_kept = kept;

		/* Progress for the operations that wait for a buffer,
		 * unless a command has been sent and everything waits for
		 * the controller to respond.
		 */
		if (bt_dev.sent_cmd == NULL) {
			cmd_deadline_restart();
		}
	} else {
		cmd_op_buf_was_kept = false;
	}
	k_spin_unlock(&bt_dev.cmd_lock, key);

	if (buf != NULL) {
		net_buf_destroy(buf);
	}

	/* An asynchronous command that waits for a buffer can now proceed */
	if (!sys_slist_is_empty(&bt_dev.cmd_op_queue)) {
		bt_tx_irq_raise();
	}
}

#define HCI_CMD_POOL_DESTROY hci_cmd_pool_destroy
#else
#define HCI_CMD_POOL_DESTROY NULL
#endif /* CONFIG_BT_CONN */

NET_BUF_POOL_FIXED_DEFINE(hci_cmd_pool, BT_BUF_CMD_TX_COUNT, CMD_BUF_SIZE, 0, HCI_CMD_POOL_DESTROY);

struct event_handler {
	uint8_t event;
	uint8_t min_len;
	void (*handler)(struct net_buf *buf);
};

#define EVENT_HANDLER(_evt, _handler, _min_len) \
{ \
	.event = _evt, \
	.handler = _handler, \
	.min_len = _min_len, \
}

static int handle_event_common(uint8_t event, struct net_buf *buf,
			       const struct event_handler *handlers, size_t num_handlers)
{
	size_t i;

	for (i = 0; i < num_handlers; i++) {
		const struct event_handler *handler = &handlers[i];

		if (handler->event != event) {
			continue;
		}

		if (buf->len < handler->min_len) {
			LOG_ERR("Too small (%u bytes) event 0x%02x", buf->len, event);
			return -EINVAL;
		}

		handler->handler(buf);
		return 0;
	}

	return -EOPNOTSUPP;
}

static void handle_event(uint8_t event, struct net_buf *buf, const struct event_handler *handlers,
			 size_t num_handlers)
{
	int err;

	err = handle_event_common(event, buf, handlers, num_handlers);
	if (err == -EOPNOTSUPP) {
		LOG_WRN("Unhandled event 0x%02x len %u: %s", event, buf->len,
			bt_hex(buf->data, buf->len));
	}

	/* Other possible errors are handled by handle_event_common function */
}

static void handle_vs_event(uint8_t event, struct net_buf *buf,
			    const struct event_handler *handlers, size_t num_handlers)
{
	int err;

	err = handle_event_common(event, buf, handlers, num_handlers);
	if (err == -EOPNOTSUPP) {
		LOG_WRN("Unhandled vendor-specific event 0x%02x len %u: %s", event, buf->len,
			bt_hex(buf->data, buf->len));
	}

	/* Other possible errors are handled by handle_event_common function */
}

void bt_send_one_host_num_completed_packets(uint16_t handle)
{
	if (!IS_ENABLED(CONFIG_BT_HCI_ACL_FLOW_CONTROL)) {
		ARG_UNUSED(handle);
		return;
	}

	struct bt_hci_cp_host_num_completed_packets *cp;
	struct bt_hci_handle_count *hc;
	struct net_buf *buf;
	int err;

	LOG_DBG("Reporting completed packet for handle %u", handle);

	buf = bt_hci_cmd_alloc(K_FOREVER);
	BT_ASSERT_MSG(buf, "Unable to alloc for Host NCP");

	cp = net_buf_add(buf, sizeof(*cp));
	cp->num_handles = 1;

	hc = net_buf_add(buf, sizeof(*hc));
	hc->handle = sys_cpu_to_le16(handle);
	hc->count  = sys_cpu_to_le16(1);

	err = bt_hci_cmd_send(BT_HCI_OP_HOST_NUM_COMPLETED_PACKETS, net_buf_take_plain(&buf));
	BT_ASSERT_MSG(err == 0, "Unable to send Host NCP (err %d)", err);
}

#if defined(CONFIG_BT_TESTING)
__weak void bt_testing_trace_event_acl_pool_destroy(struct net_buf *buf)
{
}
#endif

#if defined(CONFIG_BT_HCI_ACL_FLOW_CONTROL)
void bt_hci_host_num_completed_packets(struct net_buf *buf, enum bt_buf_type type)
{
	struct bt_hci_cp_host_num_completed_packets *cp;
	struct bt_hci_handle_count *hc;
	struct bt_conn *conn = NULL;
	uint16_t handle = acl(buf)->handle;
	uint8_t index = acl(buf)->index;

	if (IS_ENABLED(CONFIG_BT_TESTING) && type == BT_BUF_ACL_IN) {
		bt_testing_trace_event_acl_pool_destroy(buf);
	}

	net_buf_destroy(buf);

	/* Do nothing if controller to host flow control is not supported */
	if (!acl_flow_control_in_effect()) {
		return;
	}

	/* Dropped before its connection was looked up */
	if (index == BT_CONN_INDEX_INVALID) {
		return;
	}

	if (type == BT_BUF_ACL_IN) {
		conn = bt_conn_lookup_index(index);
	} else if (IS_ENABLED(CONFIG_BT_VOICE_OVER_HCI) && type == BT_BUF_SCO_IN) {
		conn = bt_conn_lookup_index_sco(index);
	} else {
		/* Unknown type. Leave the value of `conn` as `NULL`. */
	}

	if (conn == NULL) {
		LOG_WRN("Unable to look up conn with index 0x%02x type 0x%02x", index, type);
		return;
	}

	if (conn->handle != handle) {
		LOG_WRN("Conn handle mismatch 0x%04x != 0x%04x", conn->handle, handle);
		bt_conn_unref(conn);
		return;
	}

	if (conn->state != BT_CONN_CONNECTED &&
	    conn->state != BT_CONN_DISCONNECTING) {
		LOG_WRN("Not reporting packet for non-connected conn");
		bt_conn_unref(conn);
		return;
	}

	bt_conn_unref(conn);

	LOG_DBG("Reporting completed packet for handle %u", handle);

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		LOG_ERR("Unable to allocate new HCI command");
		return;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->num_handles = 1;

	hc = net_buf_add(buf, sizeof(*hc));
	hc->handle = sys_cpu_to_le16(handle);
	hc->count  = sys_cpu_to_le16(1);

	bt_hci_cmd_send(BT_HCI_OP_HOST_NUM_COMPLETED_PACKETS, net_buf_take_plain(&buf));
}
#endif /* defined(CONFIG_BT_HCI_ACL_FLOW_CONTROL) */

/* Set up an empty command buffer: reserve room for the packet indicator and
 * the HCI command header, and clear the sender state.
 */
static void cmd_buf_prepare(struct net_buf *buf)
{
	net_buf_reserve(buf, BT_HCI_PKT_CMD_HDR_SIZE);

	cmd(buf)->opcode = 0U;
	cmd(buf)->err = 0U;
	cmd(buf)->sync = NULL;
	cmd(buf)->state = NULL;
	cmd_op_clear(buf);
}

struct net_buf *bt_hci_cmd_alloc(k_timeout_t timeout)
{
	struct net_buf *buf;

	if (bt_is_work_thread() && K_TIMEOUT_EQ(timeout, K_FOREVER)) {
		bool is_blocked = false;

		/* The buffers come back with the responses to earlier commands */
		buf = net_buf_alloc(&hci_cmd_pool, CTLR_WAIT_PERIOD);
		while (buf == NULL) {
			ctlr_wait_check(&is_blocked);
			buf = net_buf_alloc(&hci_cmd_pool, CTLR_WAIT_PERIOD);
		}

		ctlr_wait_end(is_blocked);
	} else {
		buf = net_buf_alloc(&hci_cmd_pool, timeout);
	}

	if (!buf) {
		LOG_DBG("Unable to allocate a command buffer");
		return NULL;
	}

	LOG_DBG("buf %p", buf);

	cmd_buf_prepare(buf);

	return buf;
}

#if defined(CONFIG_BT_CONN)
/* Asynchronous HCI command operations. An operation is caller-owned storage
 * for one command. It is queued without a command buffer, the TX processor
 * gives it a buffer and encodes its parameters, and from then on it is sent
 * like any other command. Its state only changes with cmd_lock held, so that
 * a cancel and the command engine agree on which of them owns it.
 */
enum {
	/* Owned by the caller */
	CMD_OP_IDLE,
	/* In cmd_op_queue, without a buffer */
	CMD_OP_QUEUED,
	/* Being encoded by the TX processor, which runs the encoder without
	 * cmd_lock
	 */
	CMD_OP_ENCODING,
	/* Being encoded, and cancel was called: the command is not sent */
	CMD_OP_CANCELING,
	/* Encoded into a buffer that is waiting in cmd_tx_queue */
	CMD_OP_BUFFERED,
	/* Sent to the controller, or being completed */
	CMD_OP_SENT,
	/* In cmd_done_list, waiting for its callback to run */
	CMD_OP_DONE,
};

enum {
	/* Completed through the callback of its description, if it has one */
	CMD_OP_KIND_CB,
	/* Completed through the future of its struct bt_hci_cmd_op_fut */
	CMD_OP_KIND_FUTURE,
};

static struct bt_future *cmd_op_fut(struct bt_hci_cmd_op *op)
{
	return &CONTAINER_OF(op, struct bt_hci_cmd_op_fut, op)->fut;
}

static void cmd_done_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	while (true) {
		struct bt_hci_cmd_op *op;
		k_spinlock_key_t key;
		bt_hci_cmd_cb_t cb;
		sys_snode_t *node;
		int result;

		key = k_spin_lock(&bt_dev.cmd_lock);

		node = sys_slist_get(&bt_dev.cmd_done_list);
		if (node == NULL) {
			k_spin_unlock(&bt_dev.cmd_lock, key);
			break;
		}

		op = CONTAINER_OF(node, struct bt_hci_cmd_op, node);
		cb = op->desc->done;
		result = (op->err != 0U) ? -(int)op->err : (int)op->status;
		op->state = CMD_OP_IDLE;

		k_spin_unlock(&bt_dev.cmd_lock, key);

		/* The operation belongs to the caller again and is not
		 * accessed after this point: the callback may send it again,
		 * or release the object that it is part of.
		 */
		cb(op, result);
	}
}

/* The callbacks run from a single work item of the command engine rather
 * than from a work item in each operation, because the kernel still accesses
 * a work item after its handler has returned, and by then the operation may
 * have been released.
 */
static K_WORK_DEFINE(cmd_done_work, cmd_done_handler);

/* Hand an operation back to its caller with its result. This only resolves a
 * future or submits work, because it runs wherever a command completes: in
 * the context of the driver, of the command deadline or of bt_disable(). The
 * command buffer has already been released.
 */
static void cmd_op_complete(struct bt_hci_cmd_op *op, int result)
{
	struct bt_future *fut = NULL;
	k_spinlock_key_t key;
	uint16_t opcode;

	key = k_spin_lock(&bt_dev.cmd_lock);

	if (op->kind == CMD_OP_KIND_CB && op->desc->done != NULL) {
		__maybe_unused int err;

		op->err = (result < 0) ? (uint8_t)-result : 0U;
		op->state = CMD_OP_DONE;
		sys_slist_append(&bt_dev.cmd_done_list, &op->node);

		k_spin_unlock(&bt_dev.cmd_lock, key);

		/* The work item is never canceled, and the Bluetooth
		 * workqueue is running and never drained.
		 */
		err = bt_work_submit(&cmd_done_work);
		__ASSERT(err >= 0, "Completion work not submitted (err %d)", err);

		return;
	}

	/* The operation belongs to the caller once the lock is released, so
	 * read what is needed from it now.
	 */
	if (op->kind == CMD_OP_KIND_FUTURE) {
		fut = cmd_op_fut(op);
	}

	opcode = op->desc->opcode;
	op->state = CMD_OP_IDLE;

	k_spin_unlock(&bt_dev.cmd_lock, key);

	if (fut != NULL) {
		bt_future_complete(fut, result);
	} else if (result != 0) {
		/* There is no callback or future to report the failure */
		LOG_WRN("opcode 0x%04x failed (%d)", opcode, result);
	} else {
		/* There is no callback or future to report the success to */
	}
}

/* Detach the operation from a command buffer that is leaving the queue.
 * Called with cmd_lock held. From here on, the operation can no longer be
 * cancelled, only waited for.
 */
static struct bt_hci_cmd_op *cmd_op_detach(struct net_buf *buf)
{
	struct bt_hci_cmd_op *op = cmd(buf)->op;

	if (op != NULL) {
		cmd(buf)->op = NULL;
		op->state = CMD_OP_SENT;
	}

	return op;
}

/* Mark the operation of a command that is being passed to the driver as
 * sent. Called with cmd_lock held.
 */
static void cmd_op_sent(struct net_buf *buf)
{
	if (cmd(buf)->op != NULL) {
		cmd(buf)->op->state = CMD_OP_SENT;
	}
}

/* Handle the controller's response to the command of an operation. The
 * return parameter handler is called while the event is still available,
 * before the command buffer is released and the operation is handed back, so
 * that the data it stores is ready when the owner is notified.
 */
static int cmd_op_rsp(struct bt_hci_cmd_op *op, uint8_t status, struct net_buf *evt)
{
	int err;

	op->status = status;

	if (status != BT_HCI_ERR_SUCCESS || op->desc->rsp == NULL) {
		return status;
	}

	err = op->desc->rsp(op, evt);
	__ASSERT(err <= 0, "Handler of opcode 0x%04x returned %d", op->desc->opcode, err);

	return err;
}
#else
static struct bt_hci_cmd_op *cmd_op_detach(struct net_buf *buf)
{
	ARG_UNUSED(buf);

	return NULL;
}

static void cmd_op_sent(struct net_buf *buf)
{
	ARG_UNUSED(buf);
}

static void cmd_op_complete(struct bt_hci_cmd_op *op, int result)
{
	ARGS_UNUSED(op, result);
}

static int cmd_op_rsp(struct bt_hci_cmd_op *op, uint8_t status, struct net_buf *evt)
{
	ARGS_UNUSED(op, evt);

	return status;
}
#endif /* CONFIG_BT_CONN */

/* Remove and return the outstanding command (bt_dev.sent_cmd). If buf is not
 * NULL, the command is only removed if it is buf. Returns NULL if there is no
 * outstanding command, or if it is not buf. A failed send and
 * bt_disable() take the command here. They do so under bt_dev.cmd_lock, like
 * a response (hci_cmd_done()) and the command deadline
 * (cmd_deadline_expired()), so that exactly one of them completes it.
 */
static struct net_buf *cmd_sent_take(struct net_buf *buf)
{
	k_spinlock_key_t key;
	struct net_buf *sent;
	bool has_credit = false;

	key = k_spin_lock(&bt_dev.cmd_lock);

	sent = bt_dev.sent_cmd;
	if (sent != NULL && (buf == NULL || buf == sent)) {
		bt_dev.sent_cmd = NULL;
		/* No response has arrived to update the credit, so the
		 * controller still accepts commands if it did when the
		 * command was sent.
		 */
		has_credit = cmd_allowed;
		cmd_deadline_restart();
	} else {
		sent = NULL;
	}

	k_spin_unlock(&bt_dev.cmd_lock, key);

	if (has_credit) {
		k_sem_give(&bt_dev.ncmd_sem);
	}

	return sent;
}

/* Update the command credit from the Num_HCI_Command_Packets (ncmd) of a
 * Command Complete or Command Status event. The controller may also send such
 * an event with the opcode BT_OP_NOP, which is not a response to any command
 * and only updates this count. The count of the latest event is the valid one.
 *
 * The Host sends only one command to the controller at a time, even when the
 * controller would accept more: a response is matched to its command by
 * position and opcode alone, so if two commands with the same opcode were
 * sent, the response to the first one could complete the second one. The
 * credit (bt_dev.ncmd_sem) is therefore given only while no command is
 * outstanding (bt_dev.sent_cmd). While one is, the count is only recorded,
 * and the response to that command gives the credit based on its own count.
 */
static void cmd_credit_update(uint8_t ncmd)
{
	k_spinlock_key_t key;
	bool has_credit;

	key = k_spin_lock(&bt_dev.cmd_lock);

	cmd_allowed = (ncmd > 0U);
	has_credit = cmd_allowed && bt_dev.sent_cmd == NULL;
	if (has_credit) {
		/* Progress for a queue that was waiting for the credit */
		cmd_deadline_restart();
	}

	k_spin_unlock(&bt_dev.cmd_lock, key);

	if (has_credit) {
		k_sem_give(&bt_dev.ncmd_sem);
		bt_tx_irq_raise();
	}
}

/* Complete a command that will get no response, and release the reference
 * that the queue or the sent command held.
 */
static void cmd_complete_local(struct net_buf *buf, int err)
{
	struct bt_hci_cmd_op *op;
	k_spinlock_key_t key;

	key = k_spin_lock(&bt_dev.cmd_lock);
	op = cmd_op_detach(buf);
	k_spin_unlock(&bt_dev.cmd_lock, key);

	if (cmd(buf)->sync != NULL) {
		cmd(buf)->err = (uint8_t)-err;
		k_sem_give(cmd(buf)->sync);
	}

	net_buf_unref(buf);

	if (op != NULL) {
		cmd_op_complete(op, err);
	}
}

static bool cmd_admission_open(void)
{
	return atomic_test_bit(bt_dev.flags, BT_DEV_OPEN) &&
	       !atomic_test_bit(bt_dev.flags, BT_DEV_CMD_FAILED);
}

/* The command queue is a plain list protected by a spinlock: nothing ever
 * waits on it, and the lock lets a sender check that the transport is open and
 * queue its command atomically.
 */
static struct net_buf *cmd_tx_queue_peek(void)
{
	k_spinlock_key_t key;
	sys_snode_t *node;

	key = k_spin_lock(&bt_dev.cmd_lock);
	node = sys_slist_peek_head(&bt_dev.cmd_tx_queue);
	k_spin_unlock(&bt_dev.cmd_lock, key);

	if (node == NULL) {
		return NULL;
	}

	return CONTAINER_OF(node, struct net_buf, node);
}

/* Queue a command, unless the transport has been closed. bt_disable()
 * clears BT_DEV_OPEN before it purges the queue, and the purge takes the same
 * lock, so a command is either refused here or found by the purge, which
 * completes it like any other queued command. The same applies to the purge
 * done by the command deadline.
 *
 * Return true if the command was queued.
 */
static bool cmd_tx_queue_put(struct net_buf *buf)
{
	k_spinlock_key_t key;
	bool open;

	key = k_spin_lock(&bt_dev.cmd_lock);
	open = cmd_admission_open();
	if (open) {
		sys_slist_append(&bt_dev.cmd_tx_queue, &buf->node);
		cmd_deadline_start();
	}
	k_spin_unlock(&bt_dev.cmd_lock, key);

	return open;
}

#if defined(CONFIG_BT_CONN)
/* Start with no asynchronous command waiting for a buffer */
static void cmd_ops_init(void)
{
	sys_slist_init(&bt_dev.cmd_op_queue);
}

/* Remove the operations that have no buffer yet from their queue, to be
 * completed with cmd_ops_complete() once cmd_lock has been released. Called
 * with cmd_lock held. They are marked as being completed, so that a cancel
 * does not touch them.
 */
static void cmd_ops_take(sys_slist_t *ops)
{
	sys_snode_t *node;

	*ops = bt_dev.cmd_op_queue;
	sys_slist_init(&bt_dev.cmd_op_queue);

	SYS_SLIST_FOR_EACH_NODE(ops, node) {
		CONTAINER_OF(node, struct bt_hci_cmd_op, node)->state = CMD_OP_SENT;
	}
}

/* Detach the operations from the buffers in queue and put them in ops. The
 * caller has removed queue from cmd_tx_queue and still holds cmd_lock. The
 * operations are marked DONE, so that a cancel does not look for their
 * buffers in cmd_tx_queue, and are completed after cmd_lock has been released.
 */
static void cmd_ops_take_buffered(sys_slist_t *queue, sys_slist_t *ops)
{
	struct net_buf *buf;

	sys_slist_init(ops);

	SYS_SLIST_FOR_EACH_CONTAINER(queue, buf, node) {
		struct bt_hci_cmd_op *op = cmd(buf)->op;

		if (op != NULL) {
			cmd(buf)->op = NULL;
			op->state = CMD_OP_DONE;
			sys_slist_append(ops, &op->node);
		}
	}
}

static void cmd_ops_complete(sys_slist_t *ops, int err)
{
	while (true) {
		struct bt_hci_cmd_op *op;
		sys_snode_t *node;

		node = sys_slist_get(ops);
		if (node == NULL) {
			break;
		}

		op = CONTAINER_OF(node, struct bt_hci_cmd_op, node);

		LOG_WRN("Dropping queued command 0x%04x (%d)", op->desc->opcode, err);

		cmd_op_complete(op, err);
	}
}

/* Collect the operations of a purge. The caller has removed queue from
 * cmd_tx_queue and still holds cmd_lock. The operations encoded into the
 * buffers of queue go into buffered, and those still waiting for a buffer go
 * into ops. Returns the freed command buffer that was kept for the
 * operations, if any. After releasing cmd_lock, the caller completes both
 * lists with cmd_ops_purge_complete().
 */
static struct net_buf *cmd_ops_purge_take(sys_slist_t *queue, sys_slist_t *buffered,
					  sys_slist_t *ops)
{
	struct net_buf *kept;

	cmd_ops_take_buffered(queue, buffered);
	cmd_ops_take(ops);

	kept = cmd_op_buf;
	cmd_op_buf = NULL;

	return kept;
}

/* Free a command buffer that was kept for the operations, once cmd_lock has
 * been released.
 */
static void cmd_op_buf_free(struct net_buf *kept)
{
	if (kept != NULL) {
		net_buf_unref(kept);
	}
}

/* Complete the operations collected by cmd_ops_purge_take() with err */
static void cmd_ops_purge_complete(sys_slist_t *buffered, sys_slist_t *ops, int err)
{
	/* Not logged here: the purge logs them with their buffers */
	while (true) {
		sys_snode_t *node;

		node = sys_slist_get(buffered);
		if (node == NULL) {
			break;
		}

		cmd_op_complete(CONTAINER_OF(node, struct bt_hci_cmd_op, node), err);
	}

	cmd_ops_complete(ops, err);
}
#else
static void cmd_ops_init(void)
{
}

static struct net_buf *cmd_ops_purge_take(sys_slist_t *queue, sys_slist_t *buffered,
					  sys_slist_t *ops)
{
	ARGS_UNUSED(queue, buffered, ops);

	return NULL;
}

static void cmd_op_buf_free(struct net_buf *kept)
{
	ARG_UNUSED(kept);
}

static void cmd_ops_purge_complete(sys_slist_t *buffered, sys_slist_t *ops, int err)
{
	ARGS_UNUSED(buffered, ops, err);
}
#endif /* CONFIG_BT_CONN */

/* Drop every queued command and complete each one with err. Used when the
 * HCI transport has been closed, when the Host has given up on the
 * controller, or when nothing could be sent before the command deadline.
 */
static void hci_cmd_queue_purge(int err)
{
	k_spinlock_key_t key;
	sys_slist_t queue;
	sys_snode_t *node;
	/* Asynchronous operations, see cmd_ops_purge_take() */
	struct net_buf *kept;
	sys_slist_t buffered;
	sys_slist_t ops;

	key = k_spin_lock(&bt_dev.cmd_lock);
	queue = bt_dev.cmd_tx_queue;
	sys_slist_init(&bt_dev.cmd_tx_queue);
	kept = cmd_ops_purge_take(&queue, &buffered, &ops);
	cmd_deadline_restart();
	k_spin_unlock(&bt_dev.cmd_lock, key);

	cmd_op_buf_free(kept);

	while (true) {
		struct net_buf *buf;

		node = sys_slist_get(&queue);
		if (node == NULL) {
			break;
		}

		buf = CONTAINER_OF(node, struct net_buf, node);

		LOG_WRN("Dropping queued command 0x%04x", cmd(buf)->opcode);

		cmd_complete_local(buf, err);
	}

	cmd_ops_purge_complete(&buffered, &ops, err);

	/* A sender in the system workqueue may be waiting for the credit for a
	 * command that has now been dropped.
	 */
	k_sem_give(&bt_dev.ncmd_sem);
}

/* Complete the command that was on its way to the controller when the HCI
 * transport was closed. Its response cannot arrive any more, and its sender
 * would otherwise wait for the command deadline.
 */
static void hci_cmd_sent_purge(void)
{
	struct net_buf *buf;

	buf = cmd_sent_take(NULL);
	if (buf == NULL) {
		return;
	}

	LOG_WRN("Dropping sent command 0x%04x: HCI transport closed", cmd(buf)->opcode);

	cmd_complete_local(buf, -EHOSTDOWN);
}

/* The deadline has passed without progress. Runs in interrupt context, where
 * everything done here is allowed: taking the spinlock, giving semaphores,
 * submitting work and releasing buffers of a fixed pool. It does not assert,
 * because in interrupt context it is unknown who was waiting for the
 * controller. The synchronous senders apply that policy instead, see
 * bt_hci_cmd_send_sync().
 */
static void cmd_deadline_expired(struct k_timer *timer)
{
	k_spinlock_key_t key;
	struct net_buf *sent;
	uint16_t opcode = 0U;

	key = k_spin_lock(&bt_dev.cmd_lock);

	/* Restarted or stopped after this expiry was triggered */
	if (k_timer_remaining_ticks(timer) != 0) {
		k_spin_unlock(&bt_dev.cmd_lock, key);
		return;
	}

	if (!cmd_work_pending()) {
		cmd_deadline_active = false;
		k_spin_unlock(&bt_dev.cmd_lock, key);
		return;
	}

	if (bt_dev.sent_cmd == NULL && (sys_slist_is_empty(&bt_dev.cmd_tx_queue) || cmd_allowed)) {
		/* The controller is not the cause: no command is
		 * outstanding, and none is waiting for a credit. What remains
		 * are operations that got no command buffer, because senders
		 * that keep their responses hold the buffers, or queued
		 * commands that the TX processor has not sent. Nothing was
		 * sent, so no response can be matched to the wrong command:
		 * the unsent commands are dropped, and the Host does not give
		 * up on the controller.
		 */
		k_spin_unlock(&bt_dev.cmd_lock, key);

		hci_cmd_queue_purge(-ENOBUFS);

		LOG_ERR("Commands could not be sent before the command timeout");

		return;
	}

	/* No command is accepted from now on, so a late response has no
	 * command that it could complete by mistake. Only bt_disable()
	 * followed by bt_enable(), which resets the controller, leaves this
	 * state.
	 */
	atomic_set_bit(bt_dev.flags, BT_DEV_CMD_FAILED);

	sent = bt_dev.sent_cmd;
	bt_dev.sent_cmd = NULL;

	k_spin_unlock(&bt_dev.cmd_lock, key);

	if (sent != NULL) {
		opcode = cmd(sent)->opcode;
		cmd_complete_local(sent, -ETIMEDOUT);
	}

	hci_cmd_queue_purge(-EHOSTDOWN);

	/* The controller may fail to respond if:
	 *  - It was never programmed or connected.
	 *  - There was a fatal error.
	 *
	 * See the `BT_HCI_OP_` macros in hci_types.h or
	 * Core_v7.0, Vol 4, Part E, Section 5.4.1 and Section 7
	 * to map the opcode to the HCI command documentation.
	 * Example: 0x0c03 represents HCI_Reset command.
	 */
	LOG_ERR("Controller unresponsive, command opcode 0x%04x timeout", opcode);
}

/* Queue a command, and if check is given, only if it returns 0 when called
 * with the host lock held right before the command is queued.
 */
static int hci_cmd_queue(uint16_t opcode, struct net_buf *buf, int (*check)(const void *data),
			 const void *data)
{
	bool queued;
	int err;

	/* Make sure that the HCI transport is open and the controller is
	 * responding before attempting anything else.
	 */
	if (!cmd_admission_open()) {
		if (buf != NULL) {
			net_buf_unref(buf);
		}

		return -EHOSTDOWN;
	}

	/* With CONFIG_BT_CLASSIC the Controller may support only BR/EDR */
	if (!bt_dev_le_supported() && BT_OGF(opcode) == BT_OGF_LE) {
		LOG_DBG("opcode 0x%04x refused: no LE support", opcode);
		net_buf_drop(&buf);
		return -ENOTSUP;
	}

	if (buf == NULL) {
		buf = bt_hci_cmd_alloc(K_FOREVER);
		if (buf == NULL) {
			return -ENOBUFS;
		}
	}

	LOG_DBG("opcode 0x%04x param_len %u", opcode, buf->len);

	/* Insufficient headroom or too many parameter bytes can only happen
	 * with a buffer that was not allocated with bt_hci_cmd_alloc(). Like
	 * the other failure paths, this one owns the buffer.
	 */
	err = bt_hci_pkt_push_cmd_hdr(&buf->b, opcode);
	if (err != 0) {
		net_buf_unref(buf);
		return err;
	}

	cmd(buf)->opcode = opcode;

	/* Host Number of Completed Packets can ignore the ncmd value
	 * and does not generate any cmd complete/status events.
	 */
	if (opcode == BT_HCI_OP_HOST_NUM_COMPLETED_PACKETS) {
		err = bt_send(buf);
		if (err != 0) {
			LOG_ERR("Unable to send to driver (err %d)", err);
			net_buf_unref(buf);
		}

		return err;
	}

	/* The Host changes the objects that commands are about with the host
	 * lock held, and so does bt_disable(): what check() finds still holds
	 * when the command is queued.
	 */
	if (check != NULL) {
		bt_dev_lock();

		err = check(data);
		if (err != 0) {
			bt_dev_unlock();
			net_buf_unref(buf);
			return err;
		}
	}

	queued = cmd_tx_queue_put(buf);

	if (check != NULL) {
		bt_dev_unlock();
	}

	if (!queued) {
		net_buf_unref(buf);
		return -EHOSTDOWN;
	}

	bt_tx_irq_raise();

	return 0;
}

#if defined(CONFIG_BT_CONN)
/* Take the buffer that hci_cmd_pool_destroy() kept for the operations, if any */
static struct net_buf *cmd_op_buf_take(void)
{
	k_spinlock_key_t key;
	struct net_buf *buf;

	key = k_spin_lock(&bt_dev.cmd_lock);
	buf = cmd_op_buf;
	cmd_op_buf = NULL;
	k_spin_unlock(&bt_dev.cmd_lock, key);

	if (buf != NULL) {
		cmd_buf_prepare(buf);
	}

	return buf;
}

/* Give the queued operations their command buffers, in order, as long as the
 * command pool has free buffers. An operation that gets no buffer stays
 * queued: the pool's destroy callback keeps the next freed buffer for it and
 * wakes up the TX processor.
 */
static void cmd_ops_dispatch(void)
{
	while (!sys_slist_is_empty(&bt_dev.cmd_op_queue)) {
		struct net_buf *spare = NULL;
		struct bt_hci_cmd_op *op;
		k_spinlock_key_t key;
		struct net_buf *buf;
		sys_snode_t *node;
		int err;

		buf = cmd_op_buf_take();
		if (buf == NULL) {
			buf = bt_hci_cmd_alloc(K_NO_WAIT);
		}

		if (buf == NULL) {
			return;
		}

		key = k_spin_lock(&bt_dev.cmd_lock);

		node = cmd_admission_open() ? sys_slist_get(&bt_dev.cmd_op_queue) : NULL;
		if (node == NULL) {
			/* Cancelled or purged in the meantime */
			k_spin_unlock(&bt_dev.cmd_lock, key);
			net_buf_unref(buf);
			return;
		}

		op = CONTAINER_OF(node, struct bt_hci_cmd_op, node);

		/* The encoder is the sender's code, which must not run with
		 * interrupts locked, so it runs without cmd_lock. The
		 * operation is in no queue while it runs, so nothing else can
		 * take it: the purges rely on the check below, and a cancel
		 * can only mark it as CMD_OP_CANCELING.
		 */
		op->state = CMD_OP_ENCODING;

		/* A buffer freed since this one was taken may have been kept
		 * for the operations. If this was the last waiting operation,
		 * that buffer goes back to the pool.
		 */
		if (sys_slist_is_empty(&bt_dev.cmd_op_queue)) {
			spare = cmd_op_buf;
			cmd_op_buf = NULL;
		}

		k_spin_unlock(&bt_dev.cmd_lock, key);

		if (spare != NULL) {
			net_buf_unref(spare);
		}

		err = (op->desc->encode != NULL) ? op->desc->encode(buf, op) : 0;
		if (err == 0) {
			err = bt_hci_pkt_push_cmd_hdr(&buf->b, op->desc->opcode);
		}

		key = k_spin_lock(&bt_dev.cmd_lock);

		if (err != 0 || op->state == CMD_OP_CANCELING) {
			/* Refused by its encoder as no longer valid, or cancelled */
			err = -ECANCELED;
		} else if (!cmd_admission_open()) {
			/* The transport was closed, or the Host gave up on
			 * the controller, in the meantime.
			 */
			err = -EHOSTDOWN;
		} else {
			cmd(buf)->opcode = op->desc->opcode;
			cmd(buf)->op = op;
			op->state = CMD_OP_BUFFERED;
			sys_slist_append(&bt_dev.cmd_tx_queue, &buf->node);

			/* The deadline may have stopped, finding no work */
			cmd_deadline_start();
		}

		if (err != 0) {
			op->state = CMD_OP_SENT;
			k_spin_unlock(&bt_dev.cmd_lock, key);

			net_buf_unref(buf);
			cmd_op_complete(op, err);
			continue;
		}

		k_spin_unlock(&bt_dev.cmd_lock, key);
	}
}

bool bt_hci_cmd_op_is_pending(const struct bt_hci_cmd_op *op)
{
	k_spinlock_key_t key;
	bool pending;

	key = k_spin_lock(&bt_dev.cmd_lock);
	pending = (op->state != CMD_OP_IDLE);
	k_spin_unlock(&bt_dev.cmd_lock, key);

	return pending;
}

static int cmd_op_submit(struct bt_hci_cmd_op *op, const struct bt_hci_cmd_desc *desc,
			 uint8_t kind)
{
	k_spinlock_key_t key;

	/* The checks and the append are done under the same lock as the
	 * purge, so an operation is either refused here or found by the
	 * purge. Nothing in the operation is written before it is known to
	 * be idle, that is, owned by the caller.
	 */
	key = k_spin_lock(&bt_dev.cmd_lock);

	if (op->state != CMD_OP_IDLE) {
		k_spin_unlock(&bt_dev.cmd_lock, key);
		return -EBUSY;
	}

	if (!cmd_admission_open()) {
		k_spin_unlock(&bt_dev.cmd_lock, key);
		return -EHOSTDOWN;
	}

	/* As in bt_hci_cmd_send(): with CONFIG_BT_CLASSIC the Controller may
	 * support only BR/EDR.
	 */
	if (!bt_dev_le_supported() && BT_OGF(desc->opcode) == BT_OGF_LE) {
		k_spin_unlock(&bt_dev.cmd_lock, key);
		LOG_DBG("opcode 0x%04x refused: no LE support", desc->opcode);
		return -ENOTSUP;
	}

	op->desc = desc;
	op->kind = kind;

	if (kind == CMD_OP_KIND_FUTURE) {
		bt_future_init(cmd_op_fut(op));
	}

	op->state = CMD_OP_QUEUED;
	sys_slist_append(&bt_dev.cmd_op_queue, &op->node);
	cmd_deadline_start();

	k_spin_unlock(&bt_dev.cmd_lock, key);

	bt_tx_irq_raise();

	return 0;
}

int bt_hci_cmd_send_cb(struct bt_hci_cmd_op *op, const struct bt_hci_cmd_desc *desc)
{
	return cmd_op_submit(op, desc, CMD_OP_KIND_CB);
}

int bt_hci_cmd_send_async(struct bt_hci_cmd_op_fut *req, const struct bt_hci_cmd_desc *desc)
{
	return cmd_op_submit(&req->op, desc, CMD_OP_KIND_FUTURE);
}

int bt_hci_cmd_op_cancel(struct bt_hci_cmd_op *op)
{
	struct net_buf *retired = NULL;
	struct bt_future *fut = NULL;
	struct net_buf *buf = NULL;
	k_spinlock_key_t key;

	key = k_spin_lock(&bt_dev.cmd_lock);

	switch (op->state) {
	case CMD_OP_IDLE:
		k_spin_unlock(&bt_dev.cmd_lock, key);
		return -EALREADY;
	case CMD_OP_QUEUED:
		(void)sys_slist_find_and_remove(&bt_dev.cmd_op_queue, &op->node);
		break;
	case CMD_OP_BUFFERED:
		/* Remove the buffer from the queue right away: the TX
		 * processor only reaches it after getting a command credit,
		 * which may never come, and until then the deadline would
		 * count it as pending work.
		 */
		SYS_SLIST_FOR_EACH_CONTAINER(&bt_dev.cmd_tx_queue, retired, node) {
			if (cmd(retired)->op == op) {
				break;
			}
		}

		__ASSERT_NO_MSG(retired != NULL);
		if (retired != NULL) {
			cmd(retired)->op = NULL;
			(void)sys_slist_find_and_remove(&bt_dev.cmd_tx_queue, &retired->node);
		}
		break;
	case CMD_OP_ENCODING:
		/* The encoder may be reading the operation and the object
		 * that it is embedded in, so the operation cannot be handed
		 * back yet. The command can still be kept from being sent.
		 */
		op->state = CMD_OP_CANCELING;
		k_spin_unlock(&bt_dev.cmd_lock, key);
		return -EINPROGRESS;
	default:
		/* Sent to the controller, or being completed */
		k_spin_unlock(&bt_dev.cmd_lock, key);
		return -EINPROGRESS;
	}

	if (op->kind == CMD_OP_KIND_FUTURE) {
		fut = cmd_op_fut(op);
	}

	op->state = CMD_OP_IDLE;

	/* The deadline may have no work left */
	if (!cmd_work_pending()) {
		cmd_deadline_restart();
	}

	/* If this was the last waiting operation, a buffer kept for the
	 * operations goes back to the pool.
	 */
	if (sys_slist_is_empty(&bt_dev.cmd_op_queue)) {
		buf = cmd_op_buf;
		cmd_op_buf = NULL;
	}

	k_spin_unlock(&bt_dev.cmd_lock, key);

	if (retired != NULL) {
		net_buf_unref(retired);
	}

	if (buf != NULL) {
		net_buf_unref(buf);
	}

	/* Resolve the future so that no waiter is left blocked; a callback is
	 * not invoked
	 */
	if (fut != NULL) {
		bt_future_complete(fut, -ECANCELED);
	}

	return 0;
}
#else
static void cmd_ops_dispatch(void)
{
}
#endif /* CONFIG_BT_CONN */

int bt_hci_cmd_send(uint16_t opcode, struct net_buf *buf)
{
	return hci_cmd_queue(opcode, buf, NULL, NULL);
}

static bool process_pending_cmd(k_timeout_t timeout);

/* A command timed out while Bluetooth is being enabled, and the Controller
 * has not sent anything since the transport was opened: it is missing,
 * unpowered or does not run HCI. Nothing in the Host depends on the
 * Controller yet, so close the transport, as bt_disable() does, which stops
 * any late response from completing the command. The caller can then fail
 * instead of asserting.
 *
 * Return true if the transport is closed.
 */
static bool close_silent_transport(void)
{
	if (!atomic_test_bit(bt_dev.flags, BT_DEV_ENABLING) ||
	    !atomic_test_bit(bt_dev.flags, BT_DEV_OPEN) ||
	    atomic_test_bit(bt_dev.flags, BT_DEV_CTLR_RX)) {
		return false;
	}

	/* The TX processor holds the host lock while the driver is in send(),
	 * which can outlast the command timeout, and the transport must not be
	 * closed during a send. Holding the lock also keeps a new send from
	 * starting before the close.
	 */
	if (k_mutex_lock(&bt_dev.lock, K_NO_WAIT) != 0) {
		return false;
	}

	atomic_clear_bit(bt_dev.flags, BT_DEV_OPEN);
	hci_cmd_queue_purge(-EHOSTDOWN);

	if (bt_hci_close(bt_dev.hci) != 0) {
		atomic_set_bit(bt_dev.flags, BT_DEV_OPEN);
		bt_dev_unlock();
		return false;
	}

	bt_dev_unlock();

	/* A packet that came in before the close shows that the Controller
	 * responds, so the timeout is not the case handled here. Otherwise
	 * nothing has reached bt_recv(), so unlike in bt_disable() there is
	 * nothing on the RX queue to drop.
	 */
	if (atomic_test_bit(bt_dev.flags, BT_DEV_CTLR_RX)) {
		return false;
	}

	hci_cmd_sent_purge();
	bt_monitor_send(BT_MONITOR_CLOSE_INDEX, NULL, 0);

	return true;
}

/* Check whether the command deadline gave up on the Controller while the
 * command of a synchronous sender was outstanding or still queued. The policy
 * is to assert, except for a Controller that has sent nothing during
 * bt_enable(): it may be missing rather than broken, and bt_enable() fails
 * instead.
 *
 * Return true if the sender is to fail with -ETIMEDOUT.
 */
static bool cmd_sync_gave_up(uint16_t opcode, int err)
{
	/* Check the flag and not only the error, because the return parameter
	 * handler of an operation may fail the operation with any error.
	 */
	if ((err != -ETIMEDOUT && err != -EHOSTDOWN) ||
	    !atomic_test_bit(bt_dev.flags, BT_DEV_CMD_FAILED)) {
		return false;
	}

	if (close_silent_transport()) {
		LOG_ERR("No response from the Controller, command opcode 0x%04x timeout", opcode);
		return true;
	}

	BT_ASSERT_MSG(false, "Controller unresponsive, command opcode 0x%04x timeout", opcode);

	return false;
}

/* Convert the HCI status of the controller's response to the error number
 * that a synchronous sender returns.
 */
static int cmd_status_to_errno(uint8_t status)
{
	switch (status) {
	case BT_HCI_ERR_SUCCESS:
		return 0;
	case BT_HCI_ERR_CONN_LIMIT_EXCEEDED:
		return -ECONNREFUSED;
	case BT_HCI_ERR_INSUFFICIENT_RESOURCES:
		return -ENOMEM;
	case BT_HCI_ERR_INVALID_PARAM:
		return -EINVAL;
	case BT_HCI_ERR_CMD_DISALLOWED:
		return -EACCES;
	case BT_HCI_ERR_LIMIT_REACHED:
		return -ENOSPC;
	default:
		return -EIO;
	}
}

static int hci_cmd_send_sync(uint16_t opcode, struct net_buf *buf, struct net_buf **rsp,
			     int (*check)(const void *data), const void *data)
{
	struct k_sem sync_sem;
	uint8_t status;
	int err;

	if (!buf) {
		/* Do not wait for a buffer if the command would not be sent */
		if (!cmd_admission_open()) {
			return -EHOSTDOWN;
		}

		buf = bt_hci_cmd_alloc(K_FOREVER);
		if (!buf) {
			return -ENOBUFS;
		}
	} else {
		/* `cmd(buf)` depends on this  */
		if (net_buf_pool_get(buf->pool_id) != &hci_cmd_pool) {
			__ASSERT_NO_MSG(false);
			net_buf_unref(buf);
			return -EINVAL;
		}
	}

	LOG_DBG("buf %p opcode 0x%04x len %u", buf, opcode, buf->len);

	/* This local sem is just for suspending the current thread until the
	 * command is processed by the LL. It is given (and we are awaken) by
	 * the cmd_complete/status handlers.
	 */
	k_sem_init(&sync_sem, 0, 1);
	cmd(buf)->sync = &sync_sem;

	err = hci_cmd_queue(opcode, net_buf_ref(buf), check, data);
	if (err) {
		net_buf_unref(buf);
		return err;
	}

	/* TODO: disallow sending sync commands from syswq altogether */

	/* If the commands are processed in the syswq and we are on the
	 * syswq, then we cannot suspend and wait. We have to send the
	 * command from the current context.
	 */
	if (!IS_ENABLED(CONFIG_BT_TX_PROCESSOR_THREAD) &&
	    k_current_get() == k_sys_work_q.thread_id) {
		/* drain the command queue until we get to send the command of interest,
		 * or a purge completes it instead.
		 */
		struct net_buf *cmd = NULL;
		bool sent;

		do {
			cmd = cmd_tx_queue_peek();
			LOG_DBG("process cmd %p want %p", cmd, buf);

			/* Wait for the controller to accept the next command.
			 * If it never does, the command deadline ends the wait.
			 * The credit only wakes this thread up: a response may
			 * have set the allowed count to zero again while the
			 * command is still queued.
			 */
			sent = process_pending_cmd(K_FOREVER);

			if (!cmd_admission_open()) {
				/* The transport was closed, or the Host gave up on
				 * the controller, while draining. The purge of the
				 * queue has completed this command with an error,
				 * so there is nothing left to send.
				 */
				break;
			}
		} while (cmd != NULL && (buf != cmd || !sent) && k_sem_count_get(&sync_sem) == 0U);
	}

	/* Now that we have sent the command, suspend until the LL replies.
	 * There is no timeout here: the command deadline completes a command
	 * that gets no response. The wait cannot fail, because nothing resets
	 * the semaphore.
	 */
	(void)ctlr_sem_take(&sync_sem, K_FOREVER);

	err = -(int)cmd(buf)->err;

	if (cmd_sync_gave_up(opcode, err)) {
		net_buf_unref(buf);
		return -ETIMEDOUT;
	}

	if (err != 0) {
		LOG_WRN("opcode 0x%04x not completed (err %d)", opcode, err);
		net_buf_unref(buf);

		return err;
	}

	status = cmd(buf)->status;
	if (status) {
		LOG_WRN("opcode 0x%04x status 0x%02x %s", opcode,
			status, bt_hci_err_to_str(status));
		net_buf_unref(buf);

		return cmd_status_to_errno(status);
	}

	LOG_DBG("rsp %p opcode 0x%04x len %u", buf, opcode, buf->len);

	if (rsp) {
		*rsp = buf;
	} else {
		net_buf_unref(buf);
	}

	return 0;
}

int bt_hci_cmd_send_sync(uint16_t opcode, struct net_buf *buf, struct net_buf **rsp)
{
	return hci_cmd_send_sync(opcode, buf, rsp, NULL, NULL);
}

int bt_hci_cmd_send_sync_checked(uint16_t opcode, struct net_buf *buf, struct net_buf **rsp,
				 int (*check)(const void *data), const void *data)
{
	return hci_cmd_send_sync(opcode, buf, rsp, check, data);
}

#if defined(CONFIG_BT_CONN)
int bt_hci_cmd_op_result(const struct bt_hci_cmd_op *op, int result)
{
	uint16_t opcode = op->desc->opcode;

	if (cmd_sync_gave_up(opcode, result)) {
		return -ETIMEDOUT;
	}

	if (result < 0) {
		LOG_WRN("opcode 0x%04x not completed (err %d)", opcode, result);
		return result;
	}

	if (result > 0) {
		LOG_WRN("opcode 0x%04x status 0x%02x %s", opcode, result,
			bt_hci_err_to_str((uint8_t)result));
	}

	return cmd_status_to_errno((uint8_t)result);
}

int bt_hci_cmd_op_wait(struct bt_hci_cmd_op *op)
{
	struct bt_future *fut = cmd_op_fut(op);
	__maybe_unused int err;

	if (op->kind != CMD_OP_KIND_FUTURE) {
		__ASSERT_NO_MSG(false);
		return -EINVAL;
	}

	if (!IS_ENABLED(CONFIG_BT_TX_PROCESSOR_THREAD) &&
	    k_current_get() == k_sys_work_q.thread_id) {
		/* The TX processor runs in this thread, so its command
		 * processing is done from here until the operation has been
		 * handed back. Nothing wakes this thread up when a command
		 * buffer is freed or a command credit is given, so it polls
		 * with short waits of one millisecond. A wait that times out
		 * is the normal case: the loop then checks the future again.
		 */
		while (bt_future_wait(fut, K_NO_WAIT) != 0) {
			bool sent;

			bt_dev_lock();
			cmd_ops_dispatch();
			sent = process_pending_cmd(K_NO_WAIT);
			bt_dev_unlock();

			if (!sent) {
				(void)bt_future_wait(fut, K_MSEC(1));
			}
		}
	}

	/* Every operation is eventually handed back, and nothing resets its
	 * future until it is sent again.
	 */
	err = bt_future_wait(fut, K_FOREVER);
	__ASSERT(err == 0, "Operation not resolved (err %d)", err);

	/* The operation belongs to the caller again */
	return bt_hci_cmd_op_result(op, fut->result);
}
#endif /* CONFIG_BT_CONN */

int bt_hci_le_rand(void *buffer, size_t len)
{
	struct bt_hci_rp_le_rand *rp;
	struct net_buf *rsp;
	size_t count;
	int err;

	/* Check first that HCI_LE_Rand is supported */
	if (!bt_dev_cmd_supported(BT_DEV_CMD_LE_RAND)) {
		return -ENOTSUP;
	}

	while (len > 0) {
		/* Number of bytes to fill on this iteration */
		count = MIN(len, sizeof(rp->rand));
		/* Request the next 8 bytes over HCI */
		err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_RAND, NULL, &rsp);
		if (err) {
			return err;
		}
		/* Copy random data into buffer */
		rp = (void *)rsp->data;
		memcpy(buffer, rp->rand, count);

		net_buf_unref(rsp);
		buffer = (uint8_t *)buffer + count;
		len -= count;
	}

	return 0;
}

int bt_hci_le_read_max_data_len(uint16_t *tx_octets, uint16_t *tx_time)
{
	struct bt_hci_rp_le_read_max_data_len *rp;
	struct net_buf *rsp;
	int err;

	err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_READ_MAX_DATA_LEN, NULL, &rsp);
	if (err) {
		LOG_ERR("Failed to read DLE max data len");
		return err;
	}

	rp = (void *)rsp->data;
	*tx_octets = sys_le16_to_cpu(rp->max_tx_octets);
	*tx_time = sys_le16_to_cpu(rp->max_tx_time);
	net_buf_unref(rsp);

	if (!IN_RANGE(*tx_octets, BT_HCI_LE_MAX_TX_OCTETS_MIN, BT_HCI_LE_MAX_TX_OCTETS_MAX)) {
		LOG_WRN("tx_octets exceeds the valid range %u", *tx_octets);
	}
	if (!IN_RANGE(*tx_time, BT_HCI_LE_MAX_TX_TIME_MIN, BT_HCI_LE_MAX_TX_TIME_MAX)) {
		LOG_WRN("tx_time exceeds the valid range %u", *tx_time);
	}

	return 0;
}

uint8_t bt_get_phy(uint8_t hci_phy)
{
	switch (hci_phy) {
	case BT_HCI_LE_PHY_1M:
		return BT_GAP_LE_PHY_1M;
	case BT_HCI_LE_PHY_2M:
		return BT_GAP_LE_PHY_2M;
	case BT_HCI_LE_PHY_CODED:
		return BT_GAP_LE_PHY_CODED;
	case BT_HCI_LE_PHY_HDT:
		return BT_GAP_LE_PHY_HDT;
	default:
		return 0;
	}
}

int bt_get_df_cte_type(uint8_t hci_cte_type)
{
	switch (hci_cte_type) {
	case BT_HCI_LE_AOA_CTE:
		return BT_DF_CTE_TYPE_AOA;
	case BT_HCI_LE_AOD_CTE_1US:
		return BT_DF_CTE_TYPE_AOD_1US;
	case BT_HCI_LE_AOD_CTE_2US:
		return BT_DF_CTE_TYPE_AOD_2US;
	case BT_HCI_LE_NO_CTE:
		return BT_DF_CTE_TYPE_NONE;
	default:
		return BT_DF_CTE_TYPE_NONE;
	}
}

#if defined(CONFIG_BT_CONN_TX)
static void hci_num_completed_packets(struct net_buf *buf)
{
	struct bt_hci_evt_num_completed_packets *evt = (void *)buf->data;
	int i;

	if (sizeof(*evt) + sizeof(evt->h[0]) * evt->num_handles > buf->len) {
		LOG_ERR("evt num_handles (=%u) too large (%zu > %u)",
			evt->num_handles,
			sizeof(*evt) + sizeof(evt->h[0]) * evt->num_handles,
			buf->len);
		return;
	}

	LOG_DBG("num_handles %u", evt->num_handles);

	for (i = 0; i < evt->num_handles; i++) {
		uint16_t handle, count;
		struct bt_conn *conn;

		handle = sys_le16_to_cpu(evt->h[i].handle);
		count = sys_le16_to_cpu(evt->h[i].count);

		LOG_DBG("handle %u count %u", handle, count);

		conn = bt_conn_lookup_handle(handle, BT_CONN_TYPE_ALL);
		if (!conn) {
			LOG_ERR("No connection for handle %u", handle);
			continue;
		}

		bt_conn_tx_complete(conn, count);

		bt_conn_unref(conn);
	}
}
#endif /* CONFIG_BT_CONN_TX */

#if defined(CONFIG_BT_CONN)
static void hci_acl(struct net_buf *buf, bool after_loss)
{
	struct bt_hci_acl_hdr *hdr;
	uint16_t handle, len;
	struct bt_conn *conn;
	uint8_t flags;

	LOG_DBG("buf %p", buf);
	if (buf->len < sizeof(*hdr)) {
		LOG_ERR("Invalid HCI ACL packet size (%u)", buf->len);
		net_buf_unref(buf);
		return;
	}

	hdr = net_buf_pull_mem(buf, sizeof(*hdr));
	len = sys_le16_to_cpu(hdr->len);
	handle = sys_le16_to_cpu(hdr->handle);
	flags = bt_acl_flags(handle);

	acl(buf)->handle = bt_acl_handle(handle);
	acl(buf)->index = BT_CONN_INDEX_INVALID;

	LOG_DBG("handle %u len %u flags %u", acl(buf)->handle, len, flags);

	conn = bt_conn_lookup_handle(acl(buf)->handle, BT_CONN_TYPE_ALL);
	if (!conn) {
		LOG_ERR("Unable to find conn for handle %u", acl(buf)->handle);
		net_buf_unref(buf);
		return;
	}

	/* Before the length check, so that a dropped packet is reported as
	 * completed too.
	 */
	acl(buf)->index = bt_conn_index(conn);

	if (after_loss) {
		atomic_set_bit(conn->flags, BT_CONN_RX_LOST);
	}

	if (atomic_test_bit(conn->flags, BT_CONN_RX_LOST)) {
		/* The L2CAP data is incomplete */
		net_buf_unref(buf);

		if (conn->state == BT_CONN_CONNECTED) {
			LOG_WRN("Received data was dropped, disconnecting %p", conn);
			(void)bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_LOW_RESOURCES);
		}

		bt_conn_unref(conn);
		return;
	}

	if (buf->len != len) {
		LOG_ERR("ACL data length mismatch (%u != %u)", buf->len, len);
		net_buf_unref(buf);
		bt_conn_unref(conn);
		return;
	}

	bt_conn_recv(conn, buf, flags);
	bt_conn_unref(conn);
}

static void hci_data_buf_overflow(struct net_buf *buf)
{
	struct bt_hci_evt_data_buf_overflow *evt = (void *)buf->data;

	LOG_WRN("Data buffer overflow (link type 0x%02x)", evt->link_type);
}

#if defined(CONFIG_BT_CENTRAL)
static void set_phy_conn_param(const struct bt_conn *conn,
			       struct bt_hci_ext_conn_phy *phy)
{
	phy->conn_interval_min = sys_cpu_to_le16(conn->le.interval_min);
	phy->conn_interval_max = sys_cpu_to_le16(conn->le.interval_max);
	phy->conn_latency = sys_cpu_to_le16(conn->le.latency);
	phy->supervision_timeout = sys_cpu_to_le16(conn->le.timeout);

	phy->min_ce_len = 0;
	phy->max_ce_len = 0;
}

/* Select the initiator filter policy for connecting to devices in the Filter Accept List, or
 * accepted by the decision instructions.
 */
static uint8_t get_create_conn_filter_policy(uint32_t options)
{
	if (IS_ENABLED(CONFIG_BT_DECISION_BASED_ADV_FILTERING)) {
		if ((options & BT_CONN_LE_OPT_DECISIONS) != 0U) {
			return BT_HCI_LE_CREATE_CONN_FP_DECISION_OR_FILTER;
		}

		if ((options & BT_CONN_LE_OPT_DECISIONS_ONLY) != 0U) {
			return BT_HCI_LE_CREATE_CONN_FP_DECISION_ONLY;
		}

		if ((options & BT_CONN_LE_OPT_DECISIONS_LIST_ONLY) != 0U) {
			return BT_HCI_LE_CREATE_CONN_FP_FILTER_AND_DECISION;
		}
	}

	return BT_HCI_LE_CREATE_CONN_FP_FILTER;
}

int bt_le_create_conn_ext(const struct bt_conn *conn)
{
	struct bt_hci_cp_le_ext_create_conn *cp;
	struct bt_hci_ext_conn_phy *phy;
	struct bt_hci_cmd_state_set state;
	bool use_filter = false;
	struct net_buf *buf;
	uint8_t own_addr_type;
	int err;

	if (IS_ENABLED(CONFIG_BT_FILTER_ACCEPT_LIST)) {
		use_filter = atomic_test_bit(conn->flags, BT_CONN_AUTO_CONNECT);
	}

	err = bt_id_set_create_conn_own_addr(use_filter, &own_addr_type);
	if (err) {
		return err;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	(void)memset(cp, 0, sizeof(*cp));

	if (use_filter) {
		/* User Initiated procedure use fast scan parameters. */
		bt_addr_le_copy(&cp->peer_addr, BT_ADDR_LE_ANY);
		cp->filter_policy = get_create_conn_filter_policy(bt_dev.create_param.options);
	} else {
		const bt_addr_le_t *peer_addr = &conn->le.dst;

#if defined(CONFIG_BT_SMP)
		if (bt_dev.le.rl_entries > bt_dev.le.rl_size) {
			/* Host resolving is used, use the RPA directly. */
			peer_addr = &conn->le.resp_addr;
		}
#endif
		bt_addr_le_copy(&cp->peer_addr, peer_addr);
		cp->filter_policy = BT_HCI_LE_CREATE_CONN_FP_NO_FILTER;
	}

	cp->own_addr_type = own_addr_type;
	cp->phys = 0;

	if (!(bt_dev.create_param.options & BT_CONN_LE_OPT_NO_1M)) {
		cp->phys |= BT_HCI_LE_EXT_SCAN_PHY_1M;
		phy = net_buf_add(buf, sizeof(*phy));
		phy->scan_interval = sys_cpu_to_le16(
			bt_dev.create_param.interval);
		phy->scan_window = sys_cpu_to_le16(
			bt_dev.create_param.window);
		set_phy_conn_param(conn, phy);
	}

	if (bt_dev.create_param.options & BT_CONN_LE_OPT_CODED) {
		cp->phys |= BT_HCI_LE_EXT_SCAN_PHY_CODED;
		phy = net_buf_add(buf, sizeof(*phy));
		phy->scan_interval = sys_cpu_to_le16(
			bt_dev.create_param.interval_coded);
		phy->scan_window = sys_cpu_to_le16(
			bt_dev.create_param.window_coded);
		set_phy_conn_param(conn, phy);
	}

	bt_hci_cmd_state_set_init(buf, &state, bt_dev.flags,
				  BT_DEV_INITIATING, true);

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_EXT_CREATE_CONN, net_buf_take_plain(&buf), NULL);
}

int bt_le_create_conn_synced(const struct bt_conn *conn, const struct bt_le_ext_adv *adv,
			     uint8_t subevent)
{
	struct bt_hci_cp_le_ext_create_conn_v2 *cp;
	struct bt_hci_ext_conn_phy *phy;
	struct bt_hci_cmd_state_set state;
	struct net_buf *buf;
	uint8_t own_addr_type;
	int err;

	err = bt_id_set_create_conn_own_addr(false, &own_addr_type);
	if (err) {
		return err;
	}

	/* There shall only be one Initiating_PHYs */
	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	(void)memset(cp, 0, sizeof(*cp));

	cp->subevent = subevent;
	cp->adv_handle = adv->handle;
	bt_addr_le_copy(&cp->peer_addr, &conn->le.resp_addr);
	cp->filter_policy = BT_HCI_LE_CREATE_CONN_FP_NO_FILTER;
	cp->own_addr_type = own_addr_type;

	/* The Initiating_PHY is the secondary phy of the corresponding ext adv set */
	if (adv->options & BT_LE_ADV_OPT_CODED) {
		cp->phys = BT_HCI_LE_EXT_SCAN_PHY_CODED;
	} else if (adv->options & BT_LE_ADV_OPT_NO_2M) {
		cp->phys = BT_HCI_LE_EXT_SCAN_PHY_1M;
	} else {
		cp->phys = BT_HCI_LE_EXT_SCAN_PHY_2M;
	}

	phy = net_buf_add(buf, sizeof(*phy));
	(void)memset(phy, 0, sizeof(*phy));
	set_phy_conn_param(conn, phy);

	bt_hci_cmd_state_set_init(buf, &state, bt_dev.flags, BT_DEV_INITIATING, true);

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_EXT_CREATE_CONN_V2, net_buf_take_plain(&buf),
				    NULL);
}

static int bt_le_create_conn_legacy(const struct bt_conn *conn)
{
	struct bt_hci_cp_le_create_conn *cp;
	struct bt_hci_cmd_state_set state;
	bool use_filter = false;
	struct net_buf *buf;
	uint8_t own_addr_type;
	int err;

	if (IS_ENABLED(CONFIG_BT_FILTER_ACCEPT_LIST)) {
		use_filter = atomic_test_bit(conn->flags, BT_CONN_AUTO_CONNECT);
	}

	err = bt_id_set_create_conn_own_addr(use_filter, &own_addr_type);
	if (err) {
		return err;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	memset(cp, 0, sizeof(*cp));
	cp->own_addr_type = own_addr_type;

	if (use_filter) {
		/* User Initiated procedure use fast scan parameters. */
		bt_addr_le_copy(&cp->peer_addr, BT_ADDR_LE_ANY);
		cp->filter_policy = BT_HCI_LE_CREATE_CONN_FP_FILTER;
	} else {
		const bt_addr_le_t *peer_addr = &conn->le.dst;

#if defined(CONFIG_BT_SMP)
		if (bt_dev.le.rl_entries > bt_dev.le.rl_size) {
			/* Host resolving is used, use the RPA directly. */
			peer_addr = &conn->le.resp_addr;
		}
#endif
		bt_addr_le_copy(&cp->peer_addr, peer_addr);
		cp->filter_policy = BT_HCI_LE_CREATE_CONN_FP_NO_FILTER;
	}

	cp->scan_interval = sys_cpu_to_le16(bt_dev.create_param.interval);
	cp->scan_window = sys_cpu_to_le16(bt_dev.create_param.window);

	cp->conn_interval_min = sys_cpu_to_le16(conn->le.interval_min);
	cp->conn_interval_max = sys_cpu_to_le16(conn->le.interval_max);
	cp->conn_latency = sys_cpu_to_le16(conn->le.latency);
	cp->supervision_timeout = sys_cpu_to_le16(conn->le.timeout);

	bt_hci_cmd_state_set_init(buf, &state, bt_dev.flags,
				  BT_DEV_INITIATING, true);

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_CREATE_CONN, net_buf_take_plain(&buf), NULL);
}

int bt_le_create_conn(const struct bt_conn *conn)
{
	if (IS_ENABLED(CONFIG_BT_EXT_ADV) &&
	    BT_DEV_FEAT_LE_EXT_ADV(bt_dev.le.features)) {
		return bt_le_create_conn_ext(conn);
	}

	return bt_le_create_conn_legacy(conn);
}

int bt_le_create_conn_cancel(void)
{
	struct net_buf *buf;
	struct bt_hci_cmd_state_set state;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	bt_hci_cmd_state_set_init(buf, &state, bt_dev.flags,
				  BT_DEV_INITIATING, false);

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_CREATE_CONN_CANCEL, net_buf_take_plain(&buf),
				    NULL);
}
#endif /* CONFIG_BT_CENTRAL */

int bt_hci_disconnect(uint16_t handle, uint8_t reason)
{
	struct net_buf *buf;
	struct bt_hci_cp_disconnect *disconn;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	disconn = net_buf_add(buf, sizeof(*disconn));
	disconn->handle = sys_cpu_to_le16(handle);
	disconn->reason = reason;

	return bt_hci_cmd_send_sync(BT_HCI_OP_DISCONNECT, net_buf_take_plain(&buf), NULL);
}

static struct {
	uint16_t handle;
	uint8_t reason;
} disconnected_handles[CONFIG_BT_MAX_CONN];
/* The priority handler adds records while the RX work takes them */
static struct k_spinlock disconnected_handles_lock;

static void disconnected_handles_reset(void)
{
	(void)memset(disconnected_handles, 0, sizeof(disconnected_handles));
}

static void conn_handle_disconnected(uint16_t handle, uint8_t disconnect_reason)
{
	k_spinlock_key_t key = k_spin_lock(&disconnected_handles_lock);

	for (int i = 0; i < ARRAY_SIZE(disconnected_handles); i++) {
		if (disconnected_handles[i].handle == 0U) {
			/* Use invalid connection handle bits so that connection
			 * handle 0 can be used as a valid non-zero handle.
			 */
			disconnected_handles[i].handle = (uint16_t)~BT_ACL_HANDLE_MASK | handle;
			disconnected_handles[i].reason = disconnect_reason;
			break;
		}
	}

	k_spin_unlock(&disconnected_handles_lock, key);
}

/* Removes a record and moves the ones after it up. As a record goes into the
 * first free entry, the records stay in the order in which they came, and the
 * first record with a handle is the oldest one. Two records can have the same
 * handle when the controller gives the handle to the next connection and
 * reports these events before the Host has handled either connection complete
 * event:
 *
 * 1. LE Enhanced Connection Complete, handle H, connection 1
 * 2. Disconnection Complete, handle H, connection 1 (record 1)
 * 3. LE Enhanced Connection Complete, handle H, connection 2
 * 4. Disconnection Complete, handle H, connection 2 (record 2)
 *
 * Event 1 takes record 1, and event 3 takes record 2.
 */
static void disconnected_handle_remove(size_t index)
{
	const size_t last_index = ARRAY_SIZE(disconnected_handles) - 1U;

	(void)memmove(&disconnected_handles[index], &disconnected_handles[index + 1U],
		      (last_index - index) * sizeof(disconnected_handles[0]));
	disconnected_handles[last_index].handle = 0U;
}

/** @returns the disconnect reason. */
static uint8_t conn_handle_is_disconnected(uint16_t handle)
{
	k_spinlock_key_t key;
	uint8_t reason = 0U;

	handle |= ~BT_ACL_HANDLE_MASK;
	key = k_spin_lock(&disconnected_handles_lock);

	ARRAY_FOR_EACH(disconnected_handles, i) {
		if (disconnected_handles[i].handle == handle) {
			reason = disconnected_handles[i].reason;
			disconnected_handle_remove(i);
			break;
		}
	}

	k_spin_unlock(&disconnected_handles_lock, key);

	return reason;
}

static void conn_handle_disconnected_drop(uint16_t handle)
{
	k_spinlock_key_t key;

	handle |= (uint16_t)~BT_ACL_HANDLE_MASK;
	key = k_spin_lock(&disconnected_handles_lock);

	ARRAY_FOR_EACH(disconnected_handles, i) {
		if (disconnected_handles[i].handle == handle) {
			disconnected_handle_remove(i);
			break;
		}
	}

	k_spin_unlock(&disconnected_handles_lock, key);
}

#if defined(CONFIG_BT_CONN) && (CONFIG_BT_EXT_ADV_MAX_ADV_SET > 1)
/* Leave a disconnection with the connection complete event that waits for its
 * advertising set terminated event, see bt_dev.cached_conn_complete.
 */
static bool conn_complete_cached_disconnected(uint16_t handle, uint8_t reason)
{
	ARRAY_FOR_EACH_PTR(bt_dev.cached_conn_complete, cached) {
		if (cached->valid && cached->disconnect_reason == BT_HCI_ERR_SUCCESS &&
		    sys_le16_to_cpu(cached->evt.handle) == handle) {
			cached->disconnect_reason = reason;
			return true;
		}
	}

	return false;
}
#else
static bool conn_complete_cached_disconnected(uint16_t handle, uint8_t reason)
{
	ARGS_UNUSED(handle, reason);

	return false;
}
#endif

static void hci_disconn_complete_prio(struct net_buf *buf)
{
	struct bt_hci_evt_disconn_complete *evt = (void *)buf->data;
	uint16_t handle = sys_le16_to_cpu(evt->handle);
	struct bt_conn *conn;

	LOG_DBG("status 0x%02x %s handle %u reason 0x%02x",
		evt->status, bt_hci_err_to_str(evt->status), handle, evt->reason);

	if (evt->status) {
		return;
	}

	conn = bt_conn_lookup_handle(handle, BT_CONN_TYPE_ALL);
	if (conn != NULL && conn->state == BT_CONN_DISCONNECT_COMPLETE) {
		/* The connection has had its Disconnection Complete event, so this
		 * event is for a later connection that the controller gave the
		 * handle. If that connection is set up already, the rest of the
		 * event drops the record.
		 */
		bt_conn_unref(conn);
		conn = NULL;
	}

	if (!conn) {
		/* Priority disconnect complete event received before normal
		 * connection complete event.
		 */
		conn_handle_disconnected(handle, evt->reason);
		return;
	}

	conn->err = evt->reason;

	bt_conn_set_state(conn, BT_CONN_DISCONNECT_COMPLETE);
	bt_conn_unref(conn);
}

/* The second half of a disconnection, after BT_CONN_DISCONNECT_COMPLETE.
 * Releases the caller's reference.
 */
static void hci_conn_disconnected(struct bt_conn *conn)
{
	bt_conn_set_state(conn, BT_CONN_DISCONNECTED);

	if (!bt_conn_is_le(conn)) {
#if defined(CONFIG_BT_CLASSIC)
		if (bt_conn_is_sco(conn)) {
			bt_sco_cleanup(bt_conn_take(&conn));
			return;
		}
		/*
		 * If only for one connection session bond was set, clear keys
		 * database row for this connection.
		 */
		if (bt_conn_is_br(conn) && conn->br.link_key != NULL) {
			/*
			 * If the connection link is paired but not bond, remove
			 * the link key upon disconnection.
			 */
			if (atomic_test_and_clear_bit(conn->flags, BT_CONN_BR_NOBOND)) {
				bt_keys_link_key_clear(conn->br.link_key);
			}

			conn->br.link_key->enc_key_size = 0;
		}
#endif
		bt_conn_unref(conn);
		return;
	}

#if defined(CONFIG_BT_CENTRAL) && !defined(CONFIG_BT_FILTER_ACCEPT_LIST)
	if (atomic_test_bit(conn->flags, BT_CONN_AUTO_CONNECT)) {
		bt_conn_set_state(conn, BT_CONN_SCAN_BEFORE_INITIATING);
		/* Just a best-effort check if the scanner should be started. */
		int err = bt_le_scan_user_remove(BT_LE_SCAN_USER_NONE);

		if (err) {
			LOG_WRN("Error while updating the scanner (%d)", err);
		}
	}
#endif /* defined(CONFIG_BT_CENTRAL) && !defined(CONFIG_BT_FILTER_ACCEPT_LIST) */

	bt_conn_unref(conn);
}

void bt_hci_conn_disconnected(struct bt_conn *conn, uint8_t reason)
{
	if (conn->state == BT_CONN_DISCONNECTED) {
		/* bt_disable() from a callback has torn the connection down */
		bt_conn_unref(conn);
		return;
	}

	if (conn->state != BT_CONN_DISCONNECT_COMPLETE) {
		/* The priority handler ran before the connection was set up */
		conn->err = reason;
		bt_conn_set_state(conn, BT_CONN_DISCONNECT_COMPLETE);
	}

	hci_conn_disconnected(conn);
}

static void hci_disconn_complete(struct net_buf *buf)
{
	const struct bt_hci_evt_disconn_complete *evt = (void *)buf->data;
	uint16_t handle = sys_le16_to_cpu(evt->handle);
	struct bt_conn *conn;

	LOG_DBG("status 0x%02x %s handle %u reason 0x%02x", evt->status,
		bt_hci_err_to_str(evt->status), handle, evt->reason);

	if (evt->status != BT_HCI_ERR_SUCCESS) {
		/* The link is still up */
		LOG_ERR("Disconnecting handle %u failed, status 0x%02x", handle, evt->status);
		return;
	}

	conn = bt_conn_lookup_handle(handle, BT_CONN_TYPE_ALL);
	if (conn == NULL) {
		/* No connection complete event took what the priority handler
		 * recorded for the handle, and none will.
		 */
		conn_handle_disconnected_drop(handle);

		if (!conn_complete_cached_disconnected(handle, evt->reason)) {
			LOG_WRN("Unable to look up conn with handle %u", handle);
		}

		return;
	}

	/* A connection in the disconnect-complete state has no record left: the
	 * priority handler saw it, or its connection complete event took the
	 * record. A record for the handle then belongs to a later connection.
	 * For any other connection the connection complete event did not take
	 * what the priority handler kept: the BR/EDR handler does not look for it,
	 * and the priority handler can run between the record check of the LE
	 * handler and the connected state, with several CPUs or a receive thread at
	 * a meta-IRQ priority. The connection then goes down after its connected
	 * callback, like a connection that is lost right after it is connected.
	 */
	if (conn->state != BT_CONN_DISCONNECT_COMPLETE) {
		conn_handle_disconnected_drop(handle);
	}

	bt_hci_conn_disconnected(conn, evt->reason);
}

void bt_hci_conn_lost(struct bt_conn *conn)
{
	hci_conn_disconnected(bt_conn_ref(conn));
}

int bt_hci_le_read_remote_features(struct bt_conn *conn)
{
	struct bt_hci_cp_le_read_remote_features *cp;
	struct net_buf *buf;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);
	/* Results in BT_HCI_EVT_LE_REMOTE_FEAT_COMPLETE */
	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_READ_REMOTE_FEATURES, net_buf_take_plain(&buf),
				    NULL);
}

int bt_hci_read_remote_version(struct bt_conn *conn)
{
	struct bt_hci_cp_read_remote_version_info *cp;
	struct net_buf *buf;

	if (conn->state != BT_CONN_CONNECTED) {
		return -ENOTCONN;
	}

	/* Remote version cannot change. */
	if (atomic_test_bit(conn->flags, BT_CONN_AUTO_VERSION_INFO)) {
		return 0;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);

	return bt_hci_cmd_send_sync(BT_HCI_OP_READ_REMOTE_VERSION_INFO, net_buf_take_plain(&buf),
				    NULL);
}

/* LE Data Length Change Event is optional so this function just ignore
 * error and stack will continue to use default values.
 */
int bt_le_set_data_len(struct bt_conn *conn, uint16_t tx_octets, uint16_t tx_time)
{
	struct bt_hci_cp_le_set_data_len *cp;
	struct net_buf *buf;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);
	cp->tx_octets = sys_cpu_to_le16(tx_octets);
	cp->tx_time = sys_cpu_to_le16(tx_time);

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_DATA_LEN, net_buf_take_plain(&buf), NULL);
}

#if defined(CONFIG_BT_USER_PHY_UPDATE)
static int hci_le_read_phy(struct bt_conn *conn)
{
	struct bt_hci_cp_le_read_phy *cp;
	struct bt_hci_rp_le_read_phy *rp;
	struct net_buf *buf, *rsp;
	int err;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);

	err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_READ_PHY, net_buf_take_plain(&buf), &rsp);
	if (err) {
		return err;
	}

	rp = (void *)rsp->data;
	conn->le.phy.tx_phy = bt_get_phy(rp->tx_phy);
	conn->le.phy.rx_phy = bt_get_phy(rp->rx_phy);
	net_buf_unref(rsp);

	return 0;
}
#endif /* defined(CONFIG_BT_USER_PHY_UPDATE) */

/* Prepare the PHY preferences for a LE Set (Default) PHY command.
 *
 * A v7.0 Controller that supports HDT may move the link to the HDT PHY when the Host has no
 * preference in both directions. As the Host does not request HDT yet, replace "no preference"
 * in both directions with an explicit set of the GFSK PHYs that the Controller supports.
 *
 * A preference in one direction only can be left as the application asked: a link uses the HDT
 * PHY or a GFSK PHY in both directions, never one of each (Core 7.0, [Vol 6] Part B, Section
 * 5.1.10), so an explicit GFSK preference in one direction keeps the whole link on a GFSK PHY.
 *
 * The HDT feature bit is on LE feature page 1, which is not always read, so this is done for
 * every v7.0 or later Controller. It is not done for older Controllers, which can not support
 * HDT. Before the first LE Set Default PHY the Controller default is already explicit (1M, plus
 * 2M if supported). The caller rejects non-GFSK preference bits, so no masking is needed here.
 */
static void phy_prefs_prepare(uint8_t *all_phys, uint8_t *pref_tx_phy, uint8_t *pref_rx_phy)
{
	uint8_t gfsk;

	if (bt_dev.hci_version < BT_HCI_VERSION_7_0) {
		return;
	}

	if ((*all_phys & (BT_HCI_LE_PHY_TX_ANY | BT_HCI_LE_PHY_RX_ANY)) !=
	    (BT_HCI_LE_PHY_TX_ANY | BT_HCI_LE_PHY_RX_ANY)) {
		return;
	}

	gfsk = BT_HCI_LE_PHY_PREFER_1M;

	if (BT_FEAT_LE_PHY_2M(bt_dev.le.features)) {
		gfsk |= BT_HCI_LE_PHY_PREFER_2M;
	}

	if (BT_FEAT_LE_PHY_CODED(bt_dev.le.features)) {
		gfsk |= BT_HCI_LE_PHY_PREFER_CODED;
	}

	*all_phys &= ~(BT_HCI_LE_PHY_TX_ANY | BT_HCI_LE_PHY_RX_ANY);
	*pref_tx_phy = gfsk;
	*pref_rx_phy = gfsk;
}

int bt_le_set_default_phy(uint8_t all_phys, uint8_t pref_tx_phy, uint8_t pref_rx_phy)
{
	struct bt_hci_cp_le_set_default_phy *cp;
	struct net_buf *buf;

	phy_prefs_prepare(&all_phys, &pref_tx_phy, &pref_rx_phy);

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->all_phys = all_phys;
	cp->tx_phys = pref_tx_phy;
	cp->rx_phys = pref_rx_phy;

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_DEFAULT_PHY, net_buf_take_plain(&buf), NULL);
}

int bt_le_set_phy(struct bt_conn *conn, uint8_t all_phys,
		  uint8_t pref_tx_phy, uint8_t pref_rx_phy, uint8_t phy_opts)
{
	struct bt_hci_cp_le_set_phy *cp;
	struct net_buf *buf;

	phy_prefs_prepare(&all_phys, &pref_tx_phy, &pref_rx_phy);

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);
	cp->all_phys = all_phys;
	cp->tx_phys = pref_tx_phy;
	cp->rx_phys = pref_rx_phy;
	cp->phy_opts = phy_opts;

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_PHY, net_buf_take_plain(&buf), NULL);
}

static struct bt_conn *find_pending_connect(uint8_t role, const bt_addr_le_t *peer_addr,
					    const struct bt_le_ext_adv *ext_adv)
{
	struct bt_conn *conn;

	/*
	 * Make lookup to check if there's a connection object in
	 * CONNECT or CONNECT_AUTO state associated with passed peer LE address.
	 */
	if (IS_ENABLED(CONFIG_BT_CENTRAL) && role == BT_HCI_ROLE_CENTRAL) {
		conn = bt_conn_lookup_state_le(BT_ID_DEFAULT, peer_addr,
					       BT_CONN_INITIATING);
		if (IS_ENABLED(CONFIG_BT_FILTER_ACCEPT_LIST) && !conn) {
			conn = bt_conn_lookup_state_le(BT_ID_DEFAULT,
						       BT_ADDR_LE_NONE,
						       BT_CONN_INITIATING_FILTER_LIST);
		}

		return conn;
	}

	if (IS_ENABLED(CONFIG_BT_PERIPHERAL) && role == BT_HCI_ROLE_PERIPHERAL) {
		/* Do not fall back between directed and undirected pending connections
		 * when the terminating advertising set is known. Such a fallback can
		 * consume a reservation belonging to another active set.
		 */
		if (ext_adv != NULL) {
			if (bt_addr_le_eq(&ext_adv->target_addr, BT_ADDR_LE_ANY)) {
				/* Having multiple same-identity undirected reservations and
				 * finding the first one that might not have been the one that
				 * was used to initiate the connection is not a problem.
				 * Undirected reservations have no advertising-set association
				 * or per-set state, so any matching reservation can
				 * be consumed; one remains for each other enabled set.
				 */
				return bt_conn_lookup_state_le(ext_adv->id, BT_ADDR_LE_NONE,
							       BT_CONN_ADV_CONNECTABLE);
			}

			return bt_conn_lookup_state_le(ext_adv->id, &ext_adv->target_addr,
						       BT_CONN_ADV_DIR_CONNECTABLE);
		}

		/* In case there is no advertising handle, there can be at most one
		 * relevant peripheral advertiser. This is the case for legacy
		 * advertising, or when the controller does not support extended
		 * advertising. In this case, we can fall back to the legacy lookup
		 * behaviour.
		 */
		conn = bt_conn_lookup_state_le(bt_dev.adv_conn_id, peer_addr,
					       BT_CONN_ADV_DIR_CONNECTABLE);
		if (!conn) {
			conn = bt_conn_lookup_state_le(bt_dev.adv_conn_id,
						       BT_ADDR_LE_NONE,
						       BT_CONN_ADV_CONNECTABLE);
		}

		return conn;
	}

	return NULL;
}

static void le_conn_complete_cancel(uint8_t err)
{
	int ret;
	struct bt_conn *conn;

	/* Handle create connection cancel.
	 *
	 * There is no need to check ID address as only one
	 * connection in central role can be in pending state.
	 */
	conn = find_pending_connect(BT_HCI_ROLE_CENTRAL, NULL, NULL);
	if (!conn) {
		LOG_ERR("No pending central connection");
		return;
	}

	if (atomic_test_bit(conn->flags, BT_CONN_AUTO_CONNECT)) {
		if (!IS_ENABLED(CONFIG_BT_FILTER_ACCEPT_LIST)) {
			/* Restart passive scanner for device */
			bt_conn_set_state(conn, BT_CONN_SCAN_BEFORE_INITIATING);
		} else {
			/* Restart FAL initiator after RPA timeout. */
			ret = bt_le_create_conn(conn);
			if (ret) {
				LOG_ERR("Failed to restart initiator");
			}
		}
	} else {
		int busy_status = k_work_delayable_busy_get(&conn->deferred_work);

		if (!(busy_status & (K_WORK_QUEUED | K_WORK_DELAYED))) {
			LOG_WRN("Connection creation timeout triggered");
			conn->err = err;
			bt_conn_set_state(conn, BT_CONN_DISCONNECTED);
		} else {
			/* Restart initiator after RPA timeout. */
			ret = bt_le_create_conn(conn);
			if (ret) {
				LOG_ERR("Failed to restart initiator");
			}
		}
	}

	bt_conn_unref(conn);
}

static void le_conn_complete_adv_timeout(void)
{
	if (!(IS_ENABLED(CONFIG_BT_EXT_ADV) &&
	      BT_DEV_FEAT_LE_EXT_ADV(bt_dev.le.features))) {
		struct bt_le_ext_adv *adv = bt_le_adv_lookup_legacy();
		struct bt_conn *conn;

		/* Handle advertising timeout after high duty cycle directed
		 * advertising.
		 */

		atomic_clear_bit(adv->flags, BT_ADV_ENABLED);

		if (IS_ENABLED(CONFIG_BT_EXT_ADV) &&
		    !BT_DEV_FEAT_LE_EXT_ADV(bt_dev.le.features)) {
			/* No advertising set terminated event, must be a
			 * legacy advertiser set.
			 */
			bt_le_adv_delete_legacy();
		}

		/* There is no need to check ID address as only one
		 * connection in peripheral role can be in pending state.
		 */
		conn = find_pending_connect(BT_HCI_ROLE_PERIPHERAL, NULL, NULL);
		if (!conn) {
			LOG_ERR("No pending peripheral connection");
			return;
		}

		conn->err = BT_HCI_ERR_ADV_TIMEOUT;
		bt_conn_set_state(conn, BT_CONN_DISCONNECTED);

		bt_conn_unref(conn);
	} else if (bt_drv_quirk_no_adv_term_on_dir_timeout()) {
		/* No LE Advertising Set Terminated event follows to end the advertising set */
		bt_le_adv_high_duty_timeout();
	}
}

static void enh_conn_complete(struct bt_hci_evt_le_enh_conn_complete *evt)
{
	struct bt_conn *conn;

#if defined(CONFIG_BT_CONN) && (CONFIG_BT_EXT_ADV_MAX_ADV_SET > 1)
	if (IS_ENABLED(CONFIG_BT_PERIPHERAL) &&
		evt->role == BT_HCI_ROLE_PERIPHERAL &&
		evt->status == BT_HCI_ERR_SUCCESS &&
		(IS_ENABLED(CONFIG_BT_EXT_ADV) &&
				BT_FEAT_LE_EXT_ADV(bt_dev.le.features))) {

		/* Cache the connection complete event. Process it later.
		 * See bt_dev.cached_conn_complete.
		 */
		for (int i = 0; i < ARRAY_SIZE(bt_dev.cached_conn_complete); i++) {
			if (!bt_dev.cached_conn_complete[i].valid) {
				(void)memcpy(&bt_dev.cached_conn_complete[i].evt,
					evt,
					sizeof(struct bt_hci_evt_le_enh_conn_complete));
				bt_dev.cached_conn_complete[i].disconnect_reason =
					BT_HCI_ERR_SUCCESS;
				bt_dev.cached_conn_complete[i].valid = true;
				return;
			}
		}

		__ASSERT(false, "No more cache entries available."
				"This should not happen by design");

		return;
	}
#endif
	conn = bt_hci_le_enh_conn_complete(evt, NULL, BT_HCI_ERR_SUCCESS);
	if (conn != NULL) {
		bt_conn_unref(conn);
	}
}

static void translate_addrs(bt_addr_le_t *peer_addr, bt_addr_le_t *id_addr,
			    const struct bt_hci_evt_le_enh_conn_complete *evt, uint8_t id)
{
	if (bt_addr_le_is_resolved(&evt->peer_addr)) {
		bt_addr_le_copy_resolved(id_addr, &evt->peer_addr);
		bt_addr_le_copy_addr(peer_addr, &evt->peer_rpa, BT_ADDR_LE_RANDOM);
	} else {
		bt_addr_le_copy(id_addr, bt_lookup_id_addr(id, &evt->peer_addr));
		bt_addr_le_copy(peer_addr, &evt->peer_addr);
	}
}

static void update_conn(struct bt_conn *conn, const bt_addr_le_t *id_addr,
			const struct bt_hci_evt_le_enh_conn_complete *evt)
{
	conn->handle = sys_le16_to_cpu(evt->handle);
	bt_addr_le_copy(&conn->le.dst, id_addr);
	conn->le.interval_us = sys_le16_to_cpu(evt->interval) * BT_HCI_LE_INTERVAL_UNIT_US;
	conn->le.latency = sys_le16_to_cpu(evt->latency);
	conn->le.timeout = sys_le16_to_cpu(evt->supv_timeout);
	conn->role = evt->role;
	conn->err = 0U;

#if defined(CONFIG_BT_USER_DATA_LEN_UPDATE)
	conn->le.data_len.tx_max_len = BT_GAP_DATA_LEN_DEFAULT;
	conn->le.data_len.tx_max_time = BT_GAP_DATA_TIME_DEFAULT;
	conn->le.data_len.rx_max_len = BT_GAP_DATA_LEN_DEFAULT;
	conn->le.data_len.rx_max_time = BT_GAP_DATA_TIME_DEFAULT;
#endif
#if defined(CONFIG_BT_SUBRATING)
	conn->le.subrate.factor = 1; /* No subrating. */
	conn->le.subrate.continuation_number = 0;
#endif
#if defined(CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE)
	conn->le.mic_length = BT_HCI_ENC_MIC_LENGTH_32BIT;
	conn->le.key_schedule = BT_HCI_KEY_SCHEDULE_NONE;
#endif /* CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE */
}

struct bt_conn *bt_hci_le_enh_conn_complete(struct bt_hci_evt_le_enh_conn_complete *evt,
					    const struct bt_le_ext_adv *ext_adv,
					    uint8_t cached_disconnect_reason)
{
	__ASSERT_NO_MSG(evt->status == BT_HCI_ERR_SUCCESS);

	uint16_t handle = sys_le16_to_cpu(evt->handle);
	bt_addr_le_t peer_addr, id_addr;
	struct bt_conn *conn;
	uint8_t id;

	LOG_DBG("status 0x%02x %s handle %u role %u peer %s%s peer RPA %s",
		evt->status, bt_hci_err_to_str(evt->status), handle,
		evt->role, bt_addr_le_str(&evt->peer_addr),
		bt_addr_le_is_resolved(&evt->peer_addr) ? " (resolved)" : "",
		bt_addr_str(&evt->peer_rpa));
	LOG_DBG("local RPA %s", bt_addr_str(&evt->local_rpa));

#if defined(CONFIG_BT_SMP)
	bt_id_pending_keys_update();
#endif

	id = BT_ID_DEFAULT;
	if (evt->role == BT_HCI_ROLE_PERIPHERAL) {
		id = ext_adv != NULL ? ext_adv->id : bt_dev.adv_conn_id;
	}
	translate_addrs(&peer_addr, &id_addr, evt, id);

	conn = find_pending_connect(evt->role, &id_addr, ext_adv);

	if (IS_ENABLED(CONFIG_BT_CENTRAL) &&
	    evt->role == BT_HCI_ROLE_CENTRAL) {
		/* Clear initiating even if we are not able to add connection
		 * object to keep the host in sync with controller state.
		 */
		atomic_clear_bit(bt_dev.flags, BT_DEV_INITIATING);
	}

	if (!conn) {
		LOG_ERR("No pending conn for peer %s%s", bt_addr_le_str(&evt->peer_addr),
			bt_addr_le_is_resolved(&evt->peer_addr) ? " (resolved)" : "");
		bt_hci_disconnect(handle, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		return NULL;
	}

	update_conn(conn, &id_addr, evt);

#if defined(CONFIG_BT_USER_PHY_UPDATE)
	conn->le.phy.tx_phy = BT_GAP_LE_PHY_1M;
	conn->le.phy.rx_phy = BT_GAP_LE_PHY_1M;
#endif
	/*
	 * Use connection address (instead of identity address) as initiator
	 * or responder address. Only peripheral needs to be updated. For central all
	 * was set during outgoing connection creation.
	 */
	if (IS_ENABLED(CONFIG_BT_PERIPHERAL) &&
	    conn->role == BT_HCI_ROLE_PERIPHERAL) {
		bt_addr_le_copy(&conn->le.init_addr, &peer_addr);

		if (!(IS_ENABLED(CONFIG_BT_EXT_ADV) &&
		      BT_DEV_FEAT_LE_EXT_ADV(bt_dev.le.features))) {
			struct bt_le_ext_adv *adv = bt_le_adv_lookup_legacy();

			if (IS_ENABLED(CONFIG_BT_PRIVACY) &&
			    !atomic_test_bit(adv->flags, BT_ADV_USE_IDENTITY)) {
				if (!bt_addr_eq(&evt->local_rpa, BT_ADDR_ANY)) {
					bt_addr_le_copy_addr(&conn->le.resp_addr,
							     &evt->local_rpa,
							     BT_ADDR_LE_RANDOM);
				} else {
					bt_addr_le_copy_addr(&conn->le.resp_addr,
							     &bt_dev.random_addr,
							     BT_ADDR_LE_RANDOM);
				}
			} else {
				bt_addr_le_copy(&conn->le.resp_addr,
						&bt_dev.id_addr[conn->id]);
			}
		} else {
			/* Copy the local RPA and handle this in advertising set
			 * terminated event.
			 */
			bt_addr_le_copy_addr(&conn->le.resp_addr, &evt->local_rpa,
					     BT_ADDR_LE_RANDOM);
		}

		if (IS_ENABLED(CONFIG_BT_EXT_ADV) &&
		    !BT_DEV_FEAT_LE_EXT_ADV(bt_dev.le.features)) {
			/* No advertising set terminated event, must be a
			 * legacy advertiser set.
			 */
			bt_le_adv_delete_legacy();
		}
	}

	if (IS_ENABLED(CONFIG_BT_CENTRAL) &&
	    conn->role == BT_HCI_ROLE_CENTRAL) {
		bt_addr_le_copy(&conn->le.resp_addr, &peer_addr);

		if (IS_ENABLED(CONFIG_BT_PRIVACY)) {
			if (!bt_addr_eq(&evt->local_rpa, BT_ADDR_ANY)) {
				bt_addr_le_copy_addr(&conn->le.init_addr,
						     &evt->local_rpa, BT_ADDR_LE_RANDOM);
			} else {
				bt_addr_le_copy_addr(&conn->le.init_addr,
						     &bt_dev.random_addr, BT_ADDR_LE_RANDOM);
			}
		} else {
			bt_addr_le_copy(&conn->le.init_addr,
					&bt_dev.id_addr[conn->id]);
		}
	}

#if defined(CONFIG_BT_USER_PHY_UPDATE)
	if (IS_ENABLED(CONFIG_BT_EXT_ADV) &&
	    BT_DEV_FEAT_LE_EXT_ADV(bt_dev.le.features)) {
		int err;

		err = hci_le_read_phy(conn);
		if (err) {
			LOG_WRN("Failed to read PHY (%d)", err);
		}
	}
#endif /* defined(CONFIG_BT_USER_PHY_UPDATE) */

	/* Checked after the commands above, during which the controller may
	 * have reported a disconnection.
	 */
	const uint8_t disconnect_reason = cached_disconnect_reason != BT_HCI_ERR_SUCCESS
						  ? cached_disconnect_reason
						  : conn_handle_is_disconnected(handle);

	bt_conn_set_state(conn, BT_CONN_CONNECTED);

	if (disconnect_reason) {
		/* Mark the connection as already disconnected before calling
		 * the connected callback, so that the application cannot
		 * start sending packets
		 */
		conn->err = disconnect_reason;
		bt_conn_set_state(conn, BT_CONN_DISCONNECT_COMPLETE);
	}

	bt_conn_connected(conn);

	if (IS_ENABLED(CONFIG_BT_CENTRAL) && conn->role == BT_HCI_ROLE_CENTRAL) {
		int err;

		/* Just a best-effort check if the scanner should be started. */
		err = bt_le_scan_user_remove(BT_LE_SCAN_USER_NONE);
		if (err) {
			LOG_WRN("Error while updating the scanner (%d)", err);
		}
	}

	return conn;
}

#if defined(CONFIG_BT_PER_ADV_SYNC_RSP)
void bt_hci_le_enh_conn_complete_sync(struct bt_hci_evt_le_enh_conn_complete_v2 *evt,
				      struct bt_le_per_adv_sync *sync)
{
	__ASSERT_NO_MSG(evt->status == BT_HCI_ERR_SUCCESS);

	uint16_t handle = sys_le16_to_cpu(evt->handle);
	/* Read before anything that can wait, logging included, after which
	 * the sync object could be another sync's
	 */
	__maybe_unused const uint8_t sync_phy = sync->phy;
	bt_addr_le_t peer_addr, id_addr;
	struct bt_conn *conn;

	if (!sync->num_subevents) {
		LOG_ERR("Unexpected connection complete event");

		return;
	}

	conn = bt_conn_add_le(BT_ID_DEFAULT, BT_ADDR_LE_ANY);
	if (!conn) {
		LOG_ERR("Unable to allocate connection");
		/* Tell the controller to disconnect to keep it in sync with
		 * the host state and avoid a "rogue" connection.
		 */
		bt_hci_disconnect(handle, BT_HCI_ERR_REMOTE_USER_TERM_CONN);

		return;
	}

	LOG_DBG("status 0x%02x %s handle %u role %u peer %s%s peer RPA %s",
		evt->status, bt_hci_err_to_str(evt->status), handle,
		evt->role, bt_addr_le_str(&evt->peer_addr),
		bt_addr_le_is_resolved(&evt->peer_addr) ? " (resolved)" : "",
		bt_addr_str(&evt->peer_rpa));
	LOG_DBG("local RPA %s", bt_addr_str(&evt->local_rpa));

	if (evt->role != BT_HCI_ROLE_PERIPHERAL) {
		LOG_ERR("PAwR sync always becomes peripheral");

		return;
	}

#if defined(CONFIG_BT_SMP)
	bt_id_pending_keys_update();
#endif

	translate_addrs(&peer_addr, &id_addr, (const struct bt_hci_evt_le_enh_conn_complete *)evt,
			BT_ID_DEFAULT);
	update_conn(conn, &id_addr, (const struct bt_hci_evt_le_enh_conn_complete *)evt);

#if defined(CONFIG_BT_USER_PHY_UPDATE)
	/* The connection is always initiated on the same phy as the PAwR advertiser */
	conn->le.phy.tx_phy = sync_phy;
	conn->le.phy.rx_phy = sync_phy;
#endif

	bt_addr_le_copy(&conn->le.init_addr, &peer_addr);

	if (IS_ENABLED(CONFIG_BT_PRIVACY)) {
		bt_addr_le_copy_addr(&conn->le.resp_addr, &evt->local_rpa, BT_ADDR_LE_RANDOM);
	} else {
		bt_addr_le_copy(&conn->le.resp_addr, &bt_dev.id_addr[conn->id]);
	}

	/* Checked after the commands above, during which the controller may
	 * have reported a disconnection.
	 */
	const uint8_t disconnect_reason = conn_handle_is_disconnected(handle);

	bt_conn_set_state(conn, BT_CONN_CONNECTED);

	if (disconnect_reason) {
		/* Mark the connection as already disconnected before calling
		 * the connected callback, so that the application cannot
		 * start sending packets
		 */
		conn->err = disconnect_reason;
		bt_conn_set_state(conn, BT_CONN_DISCONNECT_COMPLETE);
	}

	bt_conn_connected(conn);

	/* Since we don't give the application a reference to manage
	 * for peripheral connections, we need to release this reference here.
	 */
	bt_conn_unref(conn);
}
#endif /* CONFIG_BT_PER_ADV_SYNC_RSP */

static void enh_conn_complete_error_handle(uint8_t status)
{
	if (IS_ENABLED(CONFIG_BT_PERIPHERAL) && status == BT_HCI_ERR_ADV_TIMEOUT) {
		le_conn_complete_adv_timeout();
		return;
	}

	if (IS_ENABLED(CONFIG_BT_CENTRAL) && status == BT_HCI_ERR_UNKNOWN_CONN_ID) {
		le_conn_complete_cancel(status);
		int err = bt_le_scan_user_remove(BT_LE_SCAN_USER_NONE);

		if (err) {
			LOG_WRN("Error while updating the scanner (%d)", err);
		}
		return;
	}

	if (IS_ENABLED(CONFIG_BT_CENTRAL) && IS_ENABLED(CONFIG_BT_PER_ADV_RSP) &&
	    status == BT_HCI_ERR_CONN_FAIL_TO_ESTAB) {
		le_conn_complete_cancel(status);

		atomic_clear_bit(bt_dev.flags, BT_DEV_INITIATING);

		return;
	}

	LOG_WRN("Unexpected status 0x%02x %s", status, bt_hci_err_to_str(status));
}

static void le_enh_conn_complete(struct net_buf *buf)
{
	struct bt_hci_evt_le_enh_conn_complete *evt =
		(struct bt_hci_evt_le_enh_conn_complete *)buf->data;

	if (evt->status != BT_HCI_ERR_SUCCESS) {
		enh_conn_complete_error_handle(evt->status);
		return;
	}

	enh_conn_complete(evt);
}

#if defined(CONFIG_BT_PER_ADV_RSP) || defined(CONFIG_BT_PER_ADV_SYNC_RSP)
static void le_enh_conn_complete_v2(struct net_buf *buf)
{
	struct bt_hci_evt_le_enh_conn_complete_v2 *evt =
		(struct bt_hci_evt_le_enh_conn_complete_v2 *)buf->data;

	if (evt->status != BT_HCI_ERR_SUCCESS) {
		enh_conn_complete_error_handle(evt->status);
		return;
	}

	if (evt->adv_handle == BT_HCI_ADV_HANDLE_INVALID &&
	    evt->sync_handle == BT_HCI_SYNC_HANDLE_INVALID) {
		/* The connection was not created via PAwR, handle the event like v1 */
		enh_conn_complete((struct bt_hci_evt_le_enh_conn_complete *)evt);
	}
#if defined(CONFIG_BT_PER_ADV_RSP)
	else if (evt->adv_handle != BT_HCI_ADV_HANDLE_INVALID &&
		 evt->sync_handle == BT_HCI_SYNC_HANDLE_INVALID) {
		/* The connection was created via PAwR advertiser, it can be handled like v1 */
		enh_conn_complete((struct bt_hci_evt_le_enh_conn_complete *)evt);
	}
#endif /* CONFIG_BT_PER_ADV_RSP */
#if defined(CONFIG_BT_PER_ADV_SYNC_RSP)
	else if (evt->adv_handle == BT_HCI_ADV_HANDLE_INVALID &&
		 evt->sync_handle != BT_HCI_SYNC_HANDLE_INVALID) {
		/* Created via PAwR sync, no adv set terminated event, needs separate handling */
		struct bt_le_per_adv_sync *sync;

		sync = bt_hci_per_adv_sync_lookup_handle(evt->sync_handle);
		if (!sync) {
			LOG_ERR("Unknown sync handle %d", evt->sync_handle);

			return;
		}

		bt_hci_le_enh_conn_complete_sync(evt, sync);
	}
#endif /* CONFIG_BT_PER_ADV_SYNC_RSP */
	else {
		LOG_ERR("Invalid connection complete event");
	}
}
#endif /* CONFIG_BT_PER_ADV_RSP || CONFIG_BT_PER_ADV_SYNC_RSP */

static void le_legacy_conn_complete(struct net_buf *buf)
{
	struct bt_hci_evt_le_conn_complete *evt = (void *)buf->data;
	struct bt_hci_evt_le_enh_conn_complete enh;

	if (evt->status != BT_HCI_ERR_SUCCESS) {
		enh_conn_complete_error_handle(evt->status);
		return;
	}

	LOG_DBG("status 0x%02x %s role %u %s",
		evt->status, bt_hci_err_to_str(evt->status), evt->role,
		bt_addr_le_str(&evt->peer_addr));

	enh.status         = evt->status;
	enh.handle         = evt->handle;
	enh.role           = evt->role;
	enh.interval       = evt->interval;
	enh.latency        = evt->latency;
	enh.supv_timeout   = evt->supv_timeout;
	enh.clock_accuracy = evt->clock_accuracy;

	bt_addr_le_copy(&enh.peer_addr, &evt->peer_addr);

	if (IS_ENABLED(CONFIG_BT_PRIVACY)) {
		bt_addr_copy(&enh.local_rpa, &bt_dev.random_addr);
	} else {
		bt_addr_copy(&enh.local_rpa, BT_ADDR_ANY);
	}

	bt_addr_copy(&enh.peer_rpa, BT_ADDR_ANY);

	enh_conn_complete(&enh);
}

static void le_remote_feat_complete(struct net_buf *buf)
{
	struct bt_hci_evt_le_remote_feat_complete *evt = (void *)buf->data;
	uint16_t handle = sys_le16_to_cpu(evt->handle);
	struct bt_conn *conn;

	conn = bt_conn_lookup_handle(handle, BT_CONN_TYPE_LE);
	if (!conn) {
		LOG_ERR("Unable to lookup conn for handle %u", handle);
		return;
	}

	if (!evt->status) {
		memcpy(conn->le.features, evt->features,
		       sizeof(conn->le.features));
	}

	atomic_set_bit(conn->flags, BT_CONN_LE_FEATURES_EXCHANGED);

	if (IS_ENABLED(CONFIG_BT_REMOTE_INFO) &&
	    (!IS_ENABLED(CONFIG_BT_REMOTE_VERSION) ||
	     atomic_test_bit(conn->flags, BT_CONN_AUTO_VERSION_INFO))) {
		bt_conn_notify_remote_info(conn);
	}

	bt_conn_unref(conn);
}

#if defined(CONFIG_BT_LE_EXTENDED_FEAT_SET)
static void le_read_all_remote_feat_complete(struct net_buf *buf)
{
	struct bt_hci_evt_le_read_all_remote_feat_complete *evt = (void *)buf->data;
	struct bt_conn *conn;
	struct bt_conn_le_read_all_remote_feat_complete params;
	uint16_t handle = sys_le16_to_cpu(evt->handle);

	LOG_DBG("Read all remote feature complete: 0x%02x %s handle %u", evt->status,
		bt_hci_err_to_str(evt->status), handle);

	conn = bt_conn_lookup_handle(handle, BT_CONN_TYPE_LE);
	if (conn == NULL) {
		LOG_ERR("Unknown conn handle 0x%04X", handle);
		return;
	}

	params.status = evt->status;

	if (params.status == BT_HCI_ERR_SUCCESS) {
		params.max_remote_page = evt->max_remote_page;
		params.max_valid_page = evt->max_valid_page;
		params.features = evt->features;
	}

	bt_conn_notify_read_all_remote_feat_complete(conn, &params);

	bt_conn_unref(conn);
}
#endif /* CONFIG_BT_LE_EXTENDED_FEAT_SET */

#if defined(CONFIG_BT_FRAME_SPACE_UPDATE)
static void le_frame_space_update_complete(struct net_buf *buf)
{
	struct bt_hci_evt_le_frame_space_update_complete *evt = (void *)buf->data;
	struct bt_conn *conn;
	struct bt_conn_le_frame_space_updated params;
	uint16_t handle = sys_le16_to_cpu(evt->handle);

	conn = bt_conn_lookup_handle(handle, BT_CONN_TYPE_LE);
	if (conn == NULL) {
		LOG_ERR("Unknown conn handle 0x%04X", handle);
		return;
	}

	params.status = evt->status;

	if (params.status == BT_HCI_ERR_SUCCESS) {
		params.phys = evt->phys;
		params.spacing_types = evt->spacing_types;
		params.frame_space = evt->frame_space;
		params.initiator = evt->initiator;
	}

	bt_conn_notify_frame_space_update_complete(conn, &params);

	bt_conn_unref(conn);
}
#endif /* CONFIG_BT_FRAME_SPACE_UPDATE */

#if defined(CONFIG_BT_DATA_LEN_UPDATE)
static void le_data_len_change(struct net_buf *buf)
{
	struct bt_hci_evt_le_data_len_change *evt = (void *)buf->data;
	uint16_t handle = sys_le16_to_cpu(evt->handle);
	struct bt_conn *conn;

	conn = bt_conn_lookup_handle(handle, BT_CONN_TYPE_LE);
	if (!conn) {
		LOG_ERR("Unable to lookup conn for handle %u", handle);
		return;
	}

#if defined(CONFIG_BT_USER_DATA_LEN_UPDATE)
	uint16_t max_tx_octets = sys_le16_to_cpu(evt->max_tx_octets);
	uint16_t max_rx_octets = sys_le16_to_cpu(evt->max_rx_octets);
	uint16_t max_tx_time = sys_le16_to_cpu(evt->max_tx_time);
	uint16_t max_rx_time = sys_le16_to_cpu(evt->max_rx_time);

	if (!IN_RANGE(max_tx_octets, BT_HCI_LE_MAX_TX_OCTETS_MIN, BT_HCI_LE_MAX_TX_OCTETS_MAX)) {
		LOG_WRN("max_tx_octets exceeds the valid range %u", max_tx_octets);
	}
	if (!IN_RANGE(max_rx_octets, BT_HCI_LE_MAX_RX_OCTETS_MIN, BT_HCI_LE_MAX_RX_OCTETS_MAX)) {
		LOG_WRN("max_rx_octets exceeds the valid range %u", max_rx_octets);
	}
	if (!IN_RANGE(max_tx_time, BT_HCI_LE_MAX_TX_TIME_MIN, BT_HCI_LE_MAX_TX_TIME_MAX)) {
		LOG_WRN("max_tx_time exceeds the valid range %u", max_tx_time);
	}
	if (!IN_RANGE(max_rx_time, BT_HCI_LE_MAX_RX_TIME_MIN, BT_HCI_LE_MAX_RX_TIME_MAX)) {
		LOG_WRN("max_rx_time exceeds the valid range %u", max_rx_time);
	}

	LOG_DBG("max. tx: %u (%uus), max. rx: %u (%uus)", max_tx_octets, max_tx_time, max_rx_octets,
		max_rx_time);

	conn->le.data_len.tx_max_len = max_tx_octets;
	conn->le.data_len.tx_max_time = max_tx_time;
	conn->le.data_len.rx_max_len = max_rx_octets;
	conn->le.data_len.rx_max_time = max_rx_time;
	bt_conn_notify_le_data_len_updated(conn);
#endif

	bt_conn_unref(conn);
}
#endif /* CONFIG_BT_DATA_LEN_UPDATE */

#if defined(CONFIG_BT_PHY_UPDATE)
static void le_phy_update_complete(struct net_buf *buf)
{
	struct bt_hci_evt_le_phy_update_complete *evt = (void *)buf->data;
	uint16_t handle = sys_le16_to_cpu(evt->handle);
	struct bt_conn *conn;

	if (evt->status != BT_HCI_ERR_SUCCESS) {
		/* The procedure failed, so the controller did not change the PHYs.
		 * TX_PHY and RX_PHY are only meaningful on success.
		 */
		LOG_WRN("status 0x%02x %s handle %u", evt->status,
			bt_hci_err_to_str(evt->status), handle);
		return;
	}

	conn = bt_conn_lookup_handle(handle, BT_CONN_TYPE_LE);
	if (!conn) {
		LOG_ERR("Unable to lookup conn for handle %u", handle);
		return;
	}

	LOG_DBG("PHY updated: tx: %u, rx: %u", evt->tx_phy, evt->rx_phy);

#if defined(CONFIG_BT_USER_PHY_UPDATE)
	conn->le.phy.tx_phy = bt_get_phy(evt->tx_phy);
	conn->le.phy.rx_phy = bt_get_phy(evt->rx_phy);
	bt_conn_notify_le_phy_updated(conn);
#endif

	bt_conn_unref(conn);
}
#endif /* CONFIG_BT_PHY_UPDATE */

bool bt_le_conn_params_valid(const struct bt_le_conn_param *param)
{
	if (IS_ENABLED(CONFIG_BT_CONN_PARAM_ANY)) {
		return true;
	}

	/* All limits according to BT Core spec 5.0 [Vol 2, Part E, 7.8.12] */

	if (param->interval_min > param->interval_max ||
	    param->interval_min < 6 || param->interval_max > 3200) {
		return false;
	}

	if (param->latency > 499) {
		return false;
	}

	if (param->timeout < 10 || param->timeout > 3200 ||
	    ((param->timeout * 4U) <=
	     ((1U + param->latency) * param->interval_max))) {
		return false;
	}

	return true;
}

static void le_conn_param_neg_reply(uint16_t handle, uint8_t reason)
{
	struct bt_hci_cp_le_conn_param_req_neg_reply *cp;
	struct net_buf *buf;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		LOG_ERR("Unable to allocate buffer");
		return;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(handle);
	cp->reason = sys_cpu_to_le16(reason);

	bt_hci_cmd_send(BT_HCI_OP_LE_CONN_PARAM_REQ_NEG_REPLY, net_buf_take_plain(&buf));
}

static int le_conn_param_req_reply(uint16_t handle,
				   const struct bt_le_conn_param *param)
{
	struct bt_hci_cp_le_conn_param_req_reply *cp;
	struct net_buf *buf;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	(void)memset(cp, 0, sizeof(*cp));

	cp->handle = sys_cpu_to_le16(handle);
	cp->interval_min = sys_cpu_to_le16(param->interval_min);
	cp->interval_max = sys_cpu_to_le16(param->interval_max);
	cp->latency = sys_cpu_to_le16(param->latency);
	cp->timeout = sys_cpu_to_le16(param->timeout);

	return bt_hci_cmd_send(BT_HCI_OP_LE_CONN_PARAM_REQ_REPLY, net_buf_take_plain(&buf));
}

static void le_conn_param_req(struct net_buf *buf)
{
	struct bt_hci_evt_le_conn_param_req *evt = (void *)buf->data;
	struct bt_le_conn_param param;
	struct bt_conn *conn;
	uint16_t handle;

	handle = sys_le16_to_cpu(evt->handle);
	param.interval_min = sys_le16_to_cpu(evt->interval_min);
	param.interval_max = sys_le16_to_cpu(evt->interval_max);
	param.latency = sys_le16_to_cpu(evt->latency);
	param.timeout = sys_le16_to_cpu(evt->timeout);

	conn = bt_conn_lookup_handle(handle, BT_CONN_TYPE_LE);
	if (!conn) {
		LOG_ERR("Unable to lookup conn for handle %u", handle);
		le_conn_param_neg_reply(handle, BT_HCI_ERR_UNKNOWN_CONN_ID);
		return;
	}

	if (!bt_conn_le_param_req(conn, &param)) {
		le_conn_param_neg_reply(handle, BT_HCI_ERR_INVALID_LL_PARAM);
	} else {
		le_conn_param_req_reply(handle, &param);
	}

	bt_conn_unref(conn);
}

static void le_conn_update_complete(struct net_buf *buf)
{
	struct bt_hci_evt_le_conn_update_complete *evt = (void *)buf->data;
	struct bt_conn *conn;
	uint16_t handle;

	handle = sys_le16_to_cpu(evt->handle);

	LOG_DBG("status 0x%02x %s, handle %u",
		evt->status, bt_hci_err_to_str(evt->status), handle);

	conn = bt_conn_lookup_handle(handle, BT_CONN_TYPE_LE);
	if (!conn) {
		LOG_ERR("Unable to lookup conn for handle %u", handle);
		return;
	}

	if (evt->status == BT_HCI_ERR_UNSUPP_REMOTE_FEATURE &&
	    conn->role == BT_HCI_ROLE_PERIPHERAL &&
	    !atomic_test_and_set_bit(conn->flags,
				     BT_CONN_PERIPHERAL_PARAM_L2CAP)) {
		/* CPR not supported, let's try L2CAP CPUP instead */
		struct bt_le_conn_param param;

		param.interval_min = conn->le.interval_min;
		param.interval_max = conn->le.interval_max;
		param.latency = conn->le.pending_latency;
		param.timeout = conn->le.pending_timeout;

		bt_l2cap_update_conn_param(conn, &param);
	} else {
		/* Only application-initiated updates that finally failed (i.e. not
		 * superseded by a host-initiated retry) are reported as rejected.
		 */
		bool notify_rejected = false;

		if (evt->status == BT_HCI_ERR_SUCCESS) {
			conn->le.interval_us =
				sys_le16_to_cpu(evt->interval) * BT_HCI_LE_INTERVAL_UNIT_US;
			conn->le.latency = sys_le16_to_cpu(evt->latency);
			conn->le.timeout = sys_le16_to_cpu(evt->supv_timeout);

			if (!IS_ENABLED(CONFIG_BT_CONN_PARAM_ANY)) {
				if (!IN_RANGE(conn->le.interval_us / BT_HCI_LE_INTERVAL_UNIT_US,
					      BT_HCI_LE_INTERVAL_MIN, BT_HCI_LE_INTERVAL_MAX)) {
					LOG_WRN("interval exceeds the valid range %u us",
						conn->le.interval_us);
				}
				if (conn->le.latency > BT_HCI_LE_PERIPHERAL_LATENCY_MAX) {
					LOG_WRN("latency exceeds the valid range 0x%04x",
						conn->le.latency);
				}
				if (!IN_RANGE(conn->le.timeout, BT_HCI_LE_SUPERVISION_TIMEOUT_MIN,
					      BT_HCI_LE_SUPERVISION_TIMEOUT_MAX)) {
					LOG_WRN("supv_timeout exceeds the valid range 0x%04x",
						conn->le.timeout);
				}
			}

#if defined(CONFIG_BT_GAP_AUTO_UPDATE_CONN_PARAMS)
			atomic_clear_bit(conn->flags,
					 BT_CONN_PERIPHERAL_PARAM_AUTO_UPDATE);
		} else if (atomic_test_bit(conn->flags,
					   BT_CONN_PERIPHERAL_PARAM_AUTO_UPDATE) &&
			   evt->status == BT_HCI_ERR_UNSUPP_LL_PARAM_VAL &&
			   conn->le.conn_param_retry_countdown) {
			conn->le.conn_param_retry_countdown--;
			bt_work_schedule(&conn->deferred_work,
					 K_MSEC(CONFIG_BT_CONN_PARAM_RETRY_TIMEOUT));
		} else {
			if (IS_ENABLED(CONFIG_BT_USER_CONN_PARAM_REJECTED)) {
				/* A host-initiated (auto) update is only reported as a
				 * rejection while the AUTO_UPDATE flag is still set. It
				 * is cleared right after, so capture the decision now.
				 */
				notify_rejected = !atomic_test_bit(conn->flags,
					BT_CONN_PERIPHERAL_PARAM_AUTO_UPDATE);
			}
			atomic_clear_bit(conn->flags,
					 BT_CONN_PERIPHERAL_PARAM_AUTO_UPDATE);
#endif /* CONFIG_BT_GAP_AUTO_UPDATE_CONN_PARAMS */

		}

		if (IS_ENABLED(CONFIG_BT_USER_CONN_PARAM_REJECTED) &&
		    !IS_ENABLED(CONFIG_BT_GAP_AUTO_UPDATE_CONN_PARAMS) &&
		    evt->status != BT_HCI_ERR_SUCCESS) {
			notify_rejected = true;
		}

		if (evt->status == BT_HCI_ERR_SUCCESS) {
			bt_conn_notify_le_param_updated(conn);
		} else if (IS_ENABLED(CONFIG_BT_USER_CONN_PARAM_REJECTED) && notify_rejected) {
			LOG_DBG("LE conn param update handle %u status 0x%02x %s", handle,
				evt->status, bt_hci_err_to_str(evt->status));
			bt_conn_notify_le_param_rejected(conn, evt->status);
		} else {
			/* No action required for failed update. */
		}
	}

	bt_conn_unref(conn);
}

#if defined(CONFIG_BT_HCI_ACL_FLOW_CONTROL)
static int set_controller_to_host_flow_control(uint8_t flow_control)
{
	struct net_buf *buf;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	net_buf_add_u8(buf, flow_control);
	return bt_hci_cmd_send_sync(BT_HCI_OP_SET_CTL_TO_HOST_FLOW, net_buf_take_plain(&buf), NULL);
}

static int set_flow_control(void)
{
	struct bt_hci_cp_host_buffer_size *hbs;
	struct net_buf *buf;
	int err;

	if (drv_quirk_no_flow_control()) {
		LOG_WRN("Controller to host flow control disabled by quirk");
		return 0;
	}

	/* Check if host flow control is actually supported */
	if (!bt_dev_cmd_supported(BT_DEV_CMD_SET_CTL_TO_HOST_FLOW)) {
		LOG_WRN("Controller to host flow control not supported");
		return 0;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	hbs = net_buf_add(buf, sizeof(*hbs));
	(void)memset(hbs, 0, sizeof(*hbs));
	hbs->acl_mtu = sys_cpu_to_le16(CONFIG_BT_BUF_ACL_RX_SIZE);
	hbs->acl_pkts = sys_cpu_to_le16(BT_BUF_HCI_ACL_RX_COUNT);
#if defined(CONFIG_BT_VOICE_OVER_HCI)
	hbs->sco_mtu = CONFIG_BT_SCO_RX_BUF_SIZE;
	hbs->sco_pkts = sys_cpu_to_le16(CONFIG_BT_SCO_RX_BUF_COUNT);
#endif /* CONFIG_BT_VOICE_OVER_HCI */

	err = bt_hci_cmd_send_sync(BT_HCI_OP_HOST_BUFFER_SIZE, net_buf_take_plain(&buf), NULL);
	if (err) {
		return err;
	}

#if defined(CONFIG_BT_HCI_SCO_FLOW_CONTROL)
	err = set_controller_to_host_flow_control(BT_HCI_CTL_TO_HOST_FLOW_ACL_ON_SCO_ON);
	if (err == 0) {
		bt_dev.br.sco_c2h_fc_enabled = true;
		return 0;
	}

	bt_dev.br.sco_c2h_fc_enabled = false;
	LOG_WRN("Controller to host flow HCI sync data packets control unsupported");
#endif /* CONFIG_BT_HCI_SCO_FLOW_CONTROL */

	return set_controller_to_host_flow_control(BT_HCI_CTL_TO_HOST_FLOW_ENABLE);
}
#endif /* CONFIG_BT_HCI_ACL_FLOW_CONTROL */

static void unpair(uint8_t id, const bt_addr_le_t *addr)
{
	struct bt_keys *keys = NULL;
	struct bt_conn *conn = bt_conn_lookup_addr_le(id, addr);
	bool was_bonded = false;

	if (conn) {
		/* Clear the conn->le.keys pointer since we'll invalidate it,
		 * and don't want any subsequent code (like disconnected
		 * callbacks) accessing it.
		 */
		if (bt_conn_is_le(conn)) {
			keys = conn->le.keys;
			conn->le.keys = NULL;
		}

		bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		bt_conn_unref(conn);
	}

	if (IS_ENABLED(CONFIG_BT_SMP)) {
		if (!keys) {
			keys = bt_keys_find_addr(id, addr);
		}

		if (keys) {
			/* A bond existed if any keys were present. */
			if (keys->keys != 0) {
				was_bonded = true;
			}

			bt_keys_clear(keys);
		}
	}

	bt_gatt_le_bond_deleted(id, addr);

	if (IS_ENABLED(CONFIG_BT_SMP) && was_bonded) {
		struct bt_conn_auth_info_cb *listener, *next;

		SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&bt_auth_info_cbs, listener,
						  next, node) {
			if (listener->bond_deleted) {
				listener->bond_deleted(id, addr);
			}
		}
	}
}

static void unpair_remote(const struct bt_bond_info *info, void *data)
{
	uint8_t *id = (uint8_t *) data;

	unpair(*id, &info->addr);
}

int bt_unpair(uint8_t id, const bt_addr_le_t *addr)
{
	if (id >= CONFIG_BT_ID_MAX) {
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_BT_SMP)) {
		if (!addr || bt_addr_le_eq(addr, BT_ADDR_LE_ANY)) {
			bt_foreach_bond(id, unpair_remote, &id);
		} else {
			unpair(id, addr);
		}
	} else {
		if (addr == NULL) {
			LOG_DBG("addr is NULL");
			return -EINVAL;
		}

		unpair(id, addr);
	}

	return 0;
}

#endif /* CONFIG_BT_CONN */

#if defined(CONFIG_BT_LE_ENCRYPTION) || defined(CONFIG_BT_CLASSIC)
enum bt_security_err bt_security_err_get(uint8_t hci_err)
{
	switch (hci_err) {
	case BT_HCI_ERR_SUCCESS:
		return BT_SECURITY_ERR_SUCCESS;
	case BT_HCI_ERR_AUTH_FAIL:
		return BT_SECURITY_ERR_AUTH_FAIL;
	case BT_HCI_ERR_PIN_OR_KEY_MISSING:
		return BT_SECURITY_ERR_PIN_OR_KEY_MISSING;
	case BT_HCI_ERR_PAIRING_NOT_SUPPORTED:
		return BT_SECURITY_ERR_PAIR_NOT_SUPPORTED;
	case BT_HCI_ERR_PAIRING_NOT_ALLOWED:
		return BT_SECURITY_ERR_PAIR_NOT_ALLOWED;
	case BT_HCI_ERR_INVALID_PARAM:
		return BT_SECURITY_ERR_INVALID_PARAM;
	default:
		return BT_SECURITY_ERR_UNSPECIFIED;
	}
}
#endif /* defined(CONFIG_BT_LE_ENCRYPTION) || defined(CONFIG_BT_CLASSIC) */

#if defined(CONFIG_BT_LE_ENCRYPTION)
/* Whether the encryption that the Controller reports for an encrypted LE link is one the Host can
 * trust: with the LTK, with or without EKS, and a known MIC length. The Host never enables
 * opportunistic encryption, so the Controller shall not report it, and reserved values are
 * erroneous (Core 7.0 Vol 1 Part E 2.4.1).
 */
static bool le_enc_mode_valid(const struct bt_conn *conn)
{
#if defined(CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE)
	return (conn->le.key_schedule == BT_HCI_KEY_SCHEDULE_NONE ||
		conn->le.key_schedule == BT_HCI_KEY_SCHEDULE_EKS) &&
	       conn->le.mic_length <= BT_HCI_ENC_MIC_LENGTH_128BIT;
#else
	ARG_UNUSED(conn);

	return true;
#endif /* CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE */
}

static bool update_sec_level(struct bt_conn *conn)
{
#if defined(CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE)
	if (conn->encrypt != 0U && !le_enc_mode_valid(conn)) {
		LOG_WRN("Unsupported encryption: key schedule 0x%02x MIC length 0x%02x",
			conn->le.key_schedule, conn->le.mic_length);

		/* Do not trust a link that uses a mode that was not requested */
		conn->encrypt = 0U;
		conn->sec_level = BT_SECURITY_L1;
		return false;
	}
#endif /* CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE */

	/* Keys that reach a non-paired connection, e.g. from BR/EDR, say nothing about a TAK */
	if (!bt_conn_le_non_paired(conn) && conn->le.keys &&
	    (conn->le.keys->flags & BT_KEYS_AUTHENTICATED)) {
		if (conn->le.keys->flags & BT_KEYS_SC &&
		    conn->le.keys->enc_size == BT_SMP_MAX_ENC_KEY_SIZE) {
			conn->sec_level = BT_SECURITY_L4;
		} else {
			conn->sec_level = BT_SECURITY_L3;
		}
	} else {
		conn->sec_level = BT_SECURITY_L2;
	}

	return !(conn->required_sec_level > conn->sec_level);
}
#endif /* CONFIG_BT_LE_ENCRYPTION */

#if defined(CONFIG_BT_LE_ENCRYPTION) || defined(CONFIG_BT_CLASSIC)
/* Common handling of the Encryption Change events. The MIC length and key schedule only apply to
 * LE links.
 */
static void encrypt_change(uint16_t handle, uint8_t status, uint8_t encrypt, uint8_t mic_length,
			   uint8_t key_schedule)
{
	struct bt_conn *conn;

	/* Only stored with CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE */
	ARG_UNUSED(mic_length);
	ARG_UNUSED(key_schedule);

	conn = bt_conn_lookup_handle(handle, BT_CONN_TYPE_ALL);
	if (!conn) {
		LOG_ERR("Unable to look up conn with handle %u", handle);
		return;
	}

	if (status) {
		bt_conn_le_tak_enc_done(conn);
		bt_conn_security_changed(conn, status,
					 bt_security_err_get(status));
		bt_conn_unref(conn);
		return;
	}

	if (conn->encrypt == encrypt) {
		LOG_WRN("No change to encryption state (encrypt 0x%02x)", encrypt);
		bt_conn_le_tak_enc_done(conn);
		bt_conn_unref(conn);
		return;
	}

#if defined(CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE)
	if (bt_conn_is_le(conn)) {
		conn->le.mic_length = mic_length;
		conn->le.key_schedule = key_schedule;
	}
#endif /* CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE */

	conn->encrypt = encrypt;

#if defined(CONFIG_BT_LE_ENCRYPTION)
	if (bt_conn_is_le(conn)) {
		/*
		 * we update keys properties only on successful encryption to
		 * avoid losing valid keys if encryption was not successful.
		 *
		 * Update keys with last pairing info for proper sec level
		 * update. This is done only for LE transport, for BR/EDR keys
		 * are updated on HCI 'Link Key Notification Event'
		 *
		 * Not with an encryption mode that update_sec_level() rejects.
		 */
		if (IS_ENABLED(CONFIG_BT_SMP) && conn->encrypt && le_enc_mode_valid(conn)) {
			bt_smp_update_keys(conn);
		}

		if (!update_sec_level(conn)) {
			status = BT_HCI_ERR_AUTH_FAIL;
		}

		/* After the encryption state and the level are recorded: bt_conn_le_tak_set()
		 * and bt_conn_set_security() look at the pending state first and at those second.
		 */
		bt_conn_le_tak_enc_done(conn);
	}
#endif /* CONFIG_BT_LE_ENCRYPTION */
#if defined(CONFIG_BT_CLASSIC)
	if (bt_conn_is_br(conn)) {
		if (!bt_br_update_sec_level(conn)) {
			bt_conn_unref(conn);
			return;
		}

		if (IS_ENABLED(CONFIG_BT_SMP)) {
			/*
			 * Start SMP over BR/EDR if we are pairing and are
			 * central on the link
			 */
			if (atomic_test_bit(conn->flags, BT_CONN_BR_PAIRED) &&
			    conn->role == BT_CONN_ROLE_CENTRAL) {
				bt_smp_br_send_pairing_req(conn);
			}
		}
	}
#endif /* CONFIG_BT_CLASSIC */

	bt_conn_security_changed(conn, status, bt_security_err_get(status));

	if (status) {
		LOG_ERR("Failed to set required security level");
		bt_conn_disconnect(conn, status);
	}

	bt_conn_unref(conn);
}

static void hci_encrypt_change(struct net_buf *buf)
{
	struct bt_hci_evt_encrypt_change *evt = (void *)buf->data;
	uint16_t handle = sys_le16_to_cpu(evt->handle);

	LOG_DBG("status 0x%02x %s handle %u encrypt 0x%02x", evt->status,
		bt_hci_err_to_str(evt->status), handle, evt->encrypt);

	/* Without the v3 event, an encrypted LE link uses the 32-bit MIC and no key schedule. */
	encrypt_change(handle, evt->status, evt->encrypt, BT_HCI_ENC_MIC_LENGTH_32BIT,
		       BT_HCI_KEY_SCHEDULE_NONE);
}

#if defined(CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE)
static void hci_encrypt_change_v3(struct net_buf *buf)
{
	struct bt_hci_evt_encrypt_change_v3 *evt = (void *)buf->data;
	uint16_t handle = sys_le16_to_cpu(evt->handle);

	LOG_DBG("status 0x%02x %s handle %u encrypt 0x%02x key size %u mic 0x%02x eks 0x%02x",
		evt->status, bt_hci_err_to_str(evt->status), handle, evt->encrypt,
		evt->enc_key_size, evt->mic_length, evt->key_schedule_enabled);

	encrypt_change(handle, evt->status, evt->encrypt, evt->mic_length,
		       evt->key_schedule_enabled);
}
#endif /* CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE */

/* Common handling of the Encryption Key Refresh Complete events. */
static void encrypt_key_refresh_complete(uint16_t handle, uint8_t status, uint8_t mic_length,
					 uint8_t key_schedule)
{
	struct bt_conn *conn;

	/* Only stored with CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE */
	ARG_UNUSED(mic_length);
	ARG_UNUSED(key_schedule);

	conn = bt_conn_lookup_handle(handle, BT_CONN_TYPE_ALL);
	if (!conn) {
		LOG_ERR("Unable to look up conn with handle %u", handle);
		return;
	}

	if (status) {
		bt_conn_security_changed(conn, status,
					 bt_security_err_get(status));
		bt_conn_unref(conn);
		return;
	}

	/*
	 * Update keys with last pairing info for proper sec level update.
	 * This is done only for LE transport. For BR/EDR transport keys are
	 * updated on HCI 'Link Key Notification Event', therefore update here
	 * only security level based on available keys and encryption state.
	 */
#if defined(CONFIG_BT_LE_ENCRYPTION)
	if (bt_conn_is_le(conn)) {
#if defined(CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE)
		conn->le.mic_length = mic_length;
		conn->le.key_schedule = key_schedule;
#endif /* CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE */

		/* Not with an encryption mode that update_sec_level() rejects */
		if (IS_ENABLED(CONFIG_BT_SMP) && le_enc_mode_valid(conn)) {
			bt_smp_update_keys(conn);
		}

		if (!update_sec_level(conn)) {
			status = BT_HCI_ERR_AUTH_FAIL;
		}
	}
#endif /* CONFIG_BT_LE_ENCRYPTION */
#if defined(CONFIG_BT_CLASSIC)
	if (bt_conn_is_br(conn)) {
		if (!bt_br_update_sec_level(conn)) {
			bt_conn_unref(conn);
			return;
		}

		if (IS_ENABLED(CONFIG_BT_SMP)) {
			/*
			 * Start SMP over BR/EDR if we are pairing and are
			 * central on the link
			 */
			if (atomic_test_bit(conn->flags, BT_CONN_BR_PAIRED) &&
			    conn->role == BT_CONN_ROLE_CENTRAL) {
				bt_smp_br_send_pairing_req(conn);
			}
		}
	}
#endif /* CONFIG_BT_CLASSIC */

	bt_conn_security_changed(conn, status, bt_security_err_get(status));
	if (status) {
		LOG_ERR("Failed to set required security level");
		bt_conn_disconnect(conn, status);
	}

	bt_conn_unref(conn);
}

static void hci_encrypt_key_refresh_complete(struct net_buf *buf)
{
	struct bt_hci_evt_encrypt_key_refresh_complete *evt = (void *)buf->data;
	uint16_t handle = sys_le16_to_cpu(evt->handle);

	LOG_DBG("status 0x%02x %s handle %u", evt->status, bt_hci_err_to_str(evt->status), handle);

	/* Without the v2 event, an encrypted LE link uses the 32-bit MIC and no key schedule. */
	encrypt_key_refresh_complete(handle, evt->status, BT_HCI_ENC_MIC_LENGTH_32BIT,
				     BT_HCI_KEY_SCHEDULE_NONE);
}

#if defined(CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE)
static void hci_encrypt_key_refresh_complete_v2(struct net_buf *buf)
{
	struct bt_hci_evt_encrypt_key_refresh_complete_v2 *evt = (void *)buf->data;
	uint16_t handle = sys_le16_to_cpu(evt->handle);

	LOG_DBG("status 0x%02x %s handle %u mic 0x%02x eks 0x%02x", evt->status,
		bt_hci_err_to_str(evt->status), handle, evt->mic_length, evt->key_schedule_enabled);

	encrypt_key_refresh_complete(handle, evt->status, evt->mic_length,
				     evt->key_schedule_enabled);
}
#endif /* CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE */
#endif /* CONFIG_BT_LE_ENCRYPTION || CONFIG_BT_CLASSIC */

#if defined(CONFIG_BT_REMOTE_VERSION)
static void bt_hci_evt_read_remote_version_complete(struct net_buf *buf)
{
	struct bt_hci_evt_remote_version_info *evt;
	struct bt_conn *conn;
	uint16_t handle;

	evt = net_buf_pull_mem(buf, sizeof(*evt));
	handle = sys_le16_to_cpu(evt->handle);
	conn = bt_conn_lookup_handle(handle, BT_CONN_TYPE_ALL);
	if (!conn) {
		LOG_ERR("No connection for handle %u", handle);
		return;
	}

	if (!evt->status) {
		conn->rv.version = evt->version;
		conn->rv.manufacturer = sys_le16_to_cpu(evt->manufacturer);
		conn->rv.subversion = sys_le16_to_cpu(evt->subversion);
	}

	atomic_set_bit(conn->flags, BT_CONN_AUTO_VERSION_INFO);

	if (IS_ENABLED(CONFIG_BT_REMOTE_INFO) &&
	    atomic_test_bit(conn->flags, BT_CONN_LE_FEATURES_EXCHANGED)) {
		/* Remote features is already present */
		bt_conn_notify_remote_info(conn);
	}

	bt_conn_unref(conn);
}
#endif /* CONFIG_BT_REMOTE_VERSION */

static void hci_hardware_error(struct net_buf *buf)
{
	struct bt_hci_evt_hardware_error *evt;

	evt = net_buf_pull_mem(buf, sizeof(*evt));

	LOG_ERR("Hardware error, hardware code: %d", evt->hardware_code);
}

#if defined(CONFIG_BT_LE_ENCRYPTION)
static void le_ltk_neg_reply(uint16_t handle)
{
	struct bt_hci_cp_le_ltk_req_neg_reply *cp;
	struct net_buf *buf;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		LOG_ERR("Out of command buffers");

		return;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(handle);

	bt_hci_cmd_send(BT_HCI_OP_LE_LTK_REQ_NEG_REPLY, net_buf_take_plain(&buf));
}

static void le_ltk_reply(uint16_t handle, uint8_t *ltk)
{
	struct bt_hci_cp_le_ltk_req_reply *cp;
	struct net_buf *buf;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		LOG_ERR("Out of command buffers");
		return;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(handle);
	memcpy(cp->ltk, ltk, sizeof(cp->ltk));

	bt_hci_cmd_send(BT_HCI_OP_LE_LTK_REQ_REPLY, net_buf_take_plain(&buf));
}

static void le_ltk_request(struct net_buf *buf)
{
	struct bt_hci_evt_le_ltk_request *evt = (void *)buf->data;
	struct bt_conn *conn;
	uint16_t handle;
	uint8_t ltk[16];
	uint64_t rand_value;
	bool reply = false;
	uint16_t ediv;

	handle = sys_le16_to_cpu(evt->handle);

	LOG_DBG("handle %u", handle);

	conn = bt_conn_lookup_handle(handle, BT_CONN_TYPE_LE);
	if (!conn) {
		LOG_ERR("Unable to lookup conn for handle %u", handle);
		return;
	}

	(void)memcpy(&rand_value, evt->rand, sizeof(rand_value));
	(void)memcpy(&ediv, evt->ediv, sizeof(ediv));

	if (IS_ENABLED(CONFIG_BT_TAK) && bt_conn_le_non_paired(conn)) {
		/* Core 7.0 Vol 3 Part C 10.6.2: a TAK goes with EDIV and Rand zero */
		if (IS_ENABLED(CONFIG_BT_PERIPHERAL) && rand_value == 0U && ediv == 0U) {
			reply = bt_conn_le_tak_take(conn, ltk);
		}
	} else if (IS_ENABLED(CONFIG_BT_SMP)) {
		reply = bt_smp_request_ltk(conn, rand_value, ediv, ltk);
	} else {
		/* No source of keys: the negative reply below */
	}

	if (reply) {
		le_ltk_reply(handle, ltk);
	} else {
		le_ltk_neg_reply(handle);
	}

	bt_conn_unref(conn);
}
#endif /* CONFIG_BT_LE_ENCRYPTION */

static void hci_reset_complete(void)
{
	atomic_t flags;

	if (IS_ENABLED(CONFIG_BT_OBSERVER)) {
		bt_scan_reset();
	}

#if defined(CONFIG_BT_CLASSIC)
	bt_br_discovery_reset();
#endif /* CONFIG_BT_CLASSIC */

	flags = (atomic_get(bt_dev.flags) & BT_DEV_PERSISTENT_FLAGS);
	atomic_set(bt_dev.flags, flags);
}

static void hci_cmd_done(uint16_t opcode, uint8_t status, struct net_buf *evt_buf)
{
	/* Original command buffer. */
	struct net_buf *buf = NULL;
	struct bt_hci_cmd_op *op = NULL;
	uint16_t expected = 0U;
	k_spinlock_key_t key;
	int result = 0;

	LOG_DBG("opcode 0x%04x status 0x%02x %s buf %p", opcode,
		status, bt_hci_err_to_str(status), evt_buf);

	/* Do not drop more before the thread that waits has run */
	atomic_clear_bit(bt_dev.flags, BT_DEV_RX_BLOCKED);

	/* Unsolicited cmd complete. This does not complete a command.
	 * The controller can send these for effect of the `ncmd` field.
	 */
	if (opcode == 0) {
		goto exit;
	}

	/* Take the original command buffer reference, unless the response
	 * is for a different command than the one sent to the controller.
	 */
	key = k_spin_lock(&bt_dev.cmd_lock);

	buf = bt_dev.sent_cmd;
	if (buf != NULL && cmd(buf)->opcode == opcode) {
		bt_dev.sent_cmd = NULL;
		op = cmd_op_detach(buf);
		cmd_deadline_restart();
	} else {
		expected = (buf != NULL) ? cmd(buf)->opcode : 0U;
		buf = NULL;
	}

	k_spin_unlock(&bt_dev.cmd_lock, key);

	if (buf == NULL) {
		if (expected != 0U) {
			LOG_ERR("OpCode 0x%04x completed instead of expected 0x%04x", opcode,
				expected);
		} else {
			LOG_ERR("No command sent for cmd complete 0x%04x", opcode);
		}

		goto exit;
	}

	if (op != NULL) {
		/* The return parameter handler reads them here. The operation
		 * is handed back below, after the buffer has been released.
		 */
		result = cmd_op_rsp(op, status, evt_buf);
		goto exit;
	}

	/* Response data is to be delivered in the original command
	 * buffer.
	 */
	if (evt_buf != buf) {
		net_buf_reset(buf);

		if (evt_buf->len > net_buf_tailroom(buf)) {
			/* The command buffer holds a response of the size that
			 * CONFIG_BT_BUF_EVT_RX_SIZE allows. A longer one cannot
			 * be handed over, so the command fails.
			 */
			LOG_ERR("Response to opcode 0x%04x too long (%u bytes)", opcode,
				evt_buf->len);
			status = BT_HCI_ERR_UNSPECIFIED;
		} else {
			net_buf_add_mem(buf, evt_buf->data, evt_buf->len);
		}
	}

	if (cmd(buf)->state && !status) {
		struct bt_hci_cmd_state_set *update = cmd(buf)->state;

		/* bt_recv() has locked the scheduler, so no thread can delete
		 * the object between the check and the update.
		 */
		if (update->gen == NULL || *update->gen == update->expected_gen) {
			atomic_set_bit_to(update->target, update->bit, update->val);
		}
	}

	/* If the command was synchronous wake up bt_hci_cmd_send_sync() */
	if (cmd(buf)->sync) {
		LOG_DBG("sync cmd released");
		cmd(buf)->status = status;
		k_sem_give(cmd(buf)->sync);
	}

exit:
	if (buf) {
		net_buf_unref(buf);
	}

	/* Only after the command buffer has been released: the owner of the
	 * operation may be slow to collect the result, and must not hold up
	 * other commands while it does.
	 */
	if (op != NULL) {
		cmd_op_complete(op, result);
	}
}

static void hci_cmd_complete(struct net_buf *buf)
{
	struct bt_hci_pkt_cmd_rsp rsp;
	int err;

	err = bt_hci_pkt_pull_cmd_complete(&buf->b, &rsp);
	if (err == -ENODATA) {
		/* The return parameters lack the status they start with, so
		 * rsp carries BT_HCI_ERR_UNSPECIFIED: the command fails below
		 * instead of leaving its sender waiting for the command timeout,
		 * and the command flow control keeps going.
		 */
		LOG_WRN("Command Complete for opcode 0x%04x without status", rsp.opcode);
	} else if (err != 0) {
		LOG_WRN("Malformed Command Complete event (err %d)", err);
		return;
	}

	LOG_DBG("opcode 0x%04x", rsp.opcode);

	/* HOST_NUM_COMPLETED_PACKETS should not generate a response under normal operation.
	 * The generation of this command ignores `ncmd_sem`, so should not be given here.
	 */
	if (rsp.opcode == BT_HCI_OP_HOST_NUM_COMPLETED_PACKETS) {
		LOG_WRN("Unexpected HOST_NUM_COMPLETED_PACKETS, status 0x%02x %s",
			rsp.status, bt_hci_err_to_str(rsp.status));
		return;
	}

	hci_cmd_done(rsp.opcode, rsp.status, buf);

	/* Also when the count allows no further command */
	cmd_credit_update(rsp.ncmd);
}

static void hci_cmd_status(struct net_buf *buf)
{
	struct bt_hci_pkt_cmd_rsp rsp;
	int err;

	err = bt_hci_pkt_pull_cmd_status(&buf->b, &rsp);
	if (err != 0) {
		/* Not reachable: the event dispatch guarantees the parameters
		 * a Command Status event consists of, so there is nothing to
		 * recover here.
		 */
		LOG_WRN("Malformed Command Status event (err %d)", err);
		return;
	}

	LOG_DBG("opcode 0x%04x", rsp.opcode);

	hci_cmd_done(rsp.opcode, rsp.status, buf);

	/* Also when the count allows no further command */
	cmd_credit_update(rsp.ncmd);
}

int bt_hci_get_conn_handle(const struct bt_conn *conn, uint16_t *conn_handle)
{
	if (conn->state != BT_CONN_CONNECTED) {
		return -ENOTCONN;
	}

	*conn_handle = conn->handle;
	return 0;
}

#if defined(CONFIG_BT_EXT_ADV)
int bt_hci_get_adv_handle(const struct bt_le_ext_adv *adv, uint8_t *adv_handle)
{
	if (!atomic_test_bit(adv->flags, BT_ADV_CREATED)) {
		return -EINVAL;
	}

	*adv_handle = adv->handle;
	return 0;
}
#endif /* CONFIG_BT_EXT_ADV */

#if defined(CONFIG_BT_PER_ADV_SYNC)
int bt_hci_get_adv_sync_handle(const struct bt_le_per_adv_sync *sync, uint16_t *sync_handle)
{
	if (!atomic_test_bit(sync->flags, BT_PER_ADV_SYNC_CREATED)) {
		return -EINVAL;
	}

	*sync_handle = sync->handle;

	return 0;
}
#endif

#if defined(CONFIG_BT_HCI_VS_EVT_USER)
int bt_hci_register_vnd_evt_cb(bt_hci_vnd_evt_cb_t cb)
{
	hci_vnd_evt_cb = cb;
	return 0;
}
#endif /* CONFIG_BT_HCI_VS_EVT_USER */

#if defined(CONFIG_BT_TRANSMIT_POWER_CONTROL)
void bt_hci_le_transmit_power_report(struct net_buf *buf)
{
	struct bt_hci_evt_le_transmit_power_report *evt;
	struct bt_conn_le_tx_power_report report;
	struct bt_conn *conn;

	evt = net_buf_pull_mem(buf, sizeof(*evt));
	conn = bt_conn_lookup_handle(sys_le16_to_cpu(evt->handle), BT_CONN_TYPE_LE);
	if (!conn) {
		LOG_ERR("Unknown conn handle 0x%04X for transmit power report",
		       sys_le16_to_cpu(evt->handle));
		return;
	}

	report.reason = evt->reason;
	report.phy = evt->phy;
	report.tx_power_level = evt->tx_power_level;
	report.tx_power_level_flag = evt->tx_power_level_flag;
	report.delta = evt->delta;

	bt_conn_notify_tx_power_report(conn, report);

	bt_conn_unref(conn);
}
#endif /* CONFIG_BT_TRANSMIT_POWER_CONTROL */

#if defined(CONFIG_BT_PATH_LOSS_MONITORING)
void bt_hci_le_path_loss_threshold_event(struct net_buf *buf)
{
	struct bt_hci_evt_le_path_loss_threshold *evt;
	struct bt_conn_le_path_loss_threshold_report report;
	struct bt_conn *conn;

	evt = net_buf_pull_mem(buf, sizeof(*evt));

	if (evt->zone_entered > BT_CONN_LE_PATH_LOSS_ZONE_ENTERED_HIGH) {
		LOG_ERR("Invalid zone %u in bt_hci_evt_le_path_loss_threshold",
			evt->zone_entered);
		return;
	}

	conn = bt_conn_lookup_handle(sys_le16_to_cpu(evt->handle), BT_CONN_TYPE_LE);
	if (!conn) {
		LOG_ERR("Unknown conn handle 0x%04X for path loss threshold report",
		       sys_le16_to_cpu(evt->handle));
		return;
	}

	if (evt->current_path_loss == BT_HCI_LE_PATH_LOSS_UNAVAILABLE) {
		report.zone = BT_CONN_LE_PATH_LOSS_ZONE_UNAVAILABLE;
		report.path_loss = BT_HCI_LE_PATH_LOSS_UNAVAILABLE;
	} else {
		report.zone = evt->zone_entered;
		report.path_loss = evt->current_path_loss;
	}

	bt_conn_notify_path_loss_threshold_report(conn, report);

	bt_conn_unref(conn);
}
#endif /* CONFIG_BT_PATH_LOSS_MONITORING */

#if defined(CONFIG_BT_SUBRATING)
void bt_hci_le_subrate_change_event(struct net_buf *buf)
{
	struct bt_hci_evt_le_subrate_change *evt;
	struct bt_conn_le_subrate_changed params;
	struct bt_conn *conn;

	evt = net_buf_pull_mem(buf, sizeof(*evt));

	conn = bt_conn_lookup_handle(sys_le16_to_cpu(evt->handle), BT_CONN_TYPE_LE);
	if (!conn) {
		LOG_ERR("Unknown conn handle 0x%04X for subrating event",
		       sys_le16_to_cpu(evt->handle));
		return;
	}

	if (evt->status == BT_HCI_ERR_SUCCESS) {
		conn->le.subrate.factor = sys_le16_to_cpu(evt->subrate_factor);
		conn->le.subrate.continuation_number = sys_le16_to_cpu(evt->continuation_number);
		conn->le.latency = sys_le16_to_cpu(evt->peripheral_latency);
		conn->le.timeout = sys_le16_to_cpu(evt->supervision_timeout);

		if (!IS_ENABLED(CONFIG_BT_CONN_PARAM_ANY)) {
			if (!IN_RANGE(conn->le.subrate.factor, BT_HCI_LE_SUBRATE_FACTOR_MIN,
				      BT_HCI_LE_SUBRATE_FACTOR_MAX)) {
				LOG_WRN("subrate_factor exceeds the valid range %d",
					conn->le.subrate.factor);
			}
			if (conn->le.latency > BT_HCI_LE_PERIPHERAL_LATENCY_MAX) {
				LOG_WRN("peripheral_latency exceeds the valid range 0x%04x",
					conn->le.latency);
			}
			if (conn->le.subrate.continuation_number > BT_HCI_LE_CONTINUATION_NUM_MAX) {
				LOG_WRN("continuation_number exceeds the valid range %d",
					conn->le.subrate.continuation_number);
			}
			if (!IN_RANGE(conn->le.timeout, BT_HCI_LE_SUPERVISION_TIMEOUT_MIN,
				      BT_HCI_LE_SUPERVISION_TIMEOUT_MAX)) {
				LOG_WRN("supervision_timeout exceeds the valid range 0x%04x",
					conn->le.timeout);
			}
		}
	}

	params.status = evt->status;
	params.factor = conn->le.subrate.factor;
	params.continuation_number = conn->le.subrate.continuation_number;
	params.peripheral_latency = conn->le.latency;
	params.supervision_timeout = conn->le.timeout;

	bt_conn_notify_subrate_change(conn, params);

	bt_conn_unref(conn);
}
#endif /* CONFIG_BT_SUBRATING */

#if defined(CONFIG_BT_SHORTER_CONNECTION_INTERVALS)
void bt_hci_le_conn_rate_change_event(struct net_buf *buf)
{
	struct bt_hci_evt_le_conn_rate_change *evt;
	struct bt_conn_le_conn_rate_changed params;
	struct bt_conn *conn;

	evt = net_buf_pull_mem(buf, sizeof(*evt));

	conn = bt_conn_lookup_handle(sys_le16_to_cpu(evt->handle), BT_CONN_TYPE_LE);
	if (conn == NULL) {
		LOG_ERR("Unknown conn handle 0x%04X for connection rate event",
			sys_le16_to_cpu(evt->handle));
		return;
	}

	if (evt->status == BT_HCI_ERR_SUCCESS) {
		conn->le.interval_us =
			BT_CONN_SCI_INTERVAL_TO_US(sys_le16_to_cpu(evt->conn_interval));
		conn->le.subrate.factor = sys_le16_to_cpu(evt->subrate_factor);
		conn->le.subrate.continuation_number = sys_le16_to_cpu(evt->continuation_number);
		conn->le.latency = sys_le16_to_cpu(evt->peripheral_latency);
		conn->le.timeout = sys_le16_to_cpu(evt->supervision_timeout);

		if (!IS_ENABLED(CONFIG_BT_CONN_PARAM_ANY)) {
			if (!IN_RANGE(conn->le.interval_us / BT_HCI_LE_SCI_INTERVAL_UNIT_US,
				      BT_HCI_LE_SCI_INTERVAL_MIN_125US,
				      BT_HCI_LE_SCI_INTERVAL_MAX_125US)) {
				LOG_WRN("interval_us exceeds the valid range %u us",
					conn->le.interval_us);
			}
			if (!IN_RANGE(conn->le.subrate.factor, BT_HCI_LE_SUBRATE_FACTOR_MIN,
				      BT_HCI_LE_SUBRATE_FACTOR_MAX)) {
				LOG_WRN("subrate_factor exceeds the valid range %d",
					conn->le.subrate.factor);
			}
			if (conn->le.latency > BT_HCI_LE_PERIPHERAL_LATENCY_MAX) {
				LOG_WRN("peripheral_latency exceeds the valid range 0x%04x",
					conn->le.latency);
			}
			if (conn->le.subrate.continuation_number > BT_HCI_LE_CONTINUATION_NUM_MAX) {
				LOG_WRN("continuation_number exceeds the valid range %d",
					conn->le.subrate.continuation_number);
			}
			if (!IN_RANGE(conn->le.timeout, BT_HCI_LE_SUPERVISION_TIMEOUT_MIN,
				      BT_HCI_LE_SUPERVISION_TIMEOUT_MAX)) {
				LOG_WRN("supervision_timeout exceeds the valid range 0x%04x",
					conn->le.timeout);
			}
		}

		params.interval_us = conn->le.interval_us;
		params.subrate_factor = conn->le.subrate.factor;
		params.continuation_number = conn->le.subrate.continuation_number;
		params.peripheral_latency = conn->le.latency;
		params.supervision_timeout_10ms = conn->le.timeout;

		bt_conn_notify_conn_rate_change(conn, evt->status, &params);
	} else {
		bt_conn_notify_conn_rate_change(conn, evt->status, NULL);
	}

	bt_conn_unref(conn);
}
#endif /* CONFIG_BT_SHORTER_CONNECTION_INTERVALS */

static const struct event_handler vs_events[] = {
#if defined(CONFIG_BT_DF_VS_CL_IQ_REPORT_16_BITS_IQ_SAMPLES)
	EVENT_HANDLER(BT_HCI_EVT_VS_LE_CONNECTIONLESS_IQ_REPORT,
		      bt_hci_le_vs_df_connectionless_iq_report,
		      sizeof(struct bt_hci_evt_vs_le_connectionless_iq_report)),
#endif /* CONFIG_BT_DF_VS_CL_IQ_REPORT_16_BITS_IQ_SAMPLES */
#if defined(CONFIG_BT_DF_VS_CONN_IQ_REPORT_16_BITS_IQ_SAMPLES)
	EVENT_HANDLER(BT_HCI_EVT_VS_LE_CONNECTION_IQ_REPORT, bt_hci_le_vs_df_connection_iq_report,
		      sizeof(struct bt_hci_evt_vs_le_connection_iq_report)),
#endif /* CONFIG_BT_DF_VS_CONN_IQ_REPORT_16_BITS_IQ_SAMPLES */
};

static void hci_vendor_event(struct net_buf *buf)
{
	bool handled = false;

#if defined(CONFIG_BT_HCI_VS_EVT_USER)
	if (hci_vnd_evt_cb) {
		struct net_buf_simple_state state;

		net_buf_simple_save(&buf->b, &state);

		handled = hci_vnd_evt_cb(&buf->b);

		net_buf_simple_restore(&buf->b, &state);
	}
#endif /* CONFIG_BT_HCI_VS_EVT_USER */

	if (IS_ENABLED(CONFIG_BT_HCI_VS) && !handled) {
		struct bt_hci_evt_vs *evt;

		evt = net_buf_pull_mem(buf, sizeof(*evt));

		LOG_DBG("subevent 0x%02x", evt->subevent);

		handle_vs_event(evt->subevent, buf, vs_events, ARRAY_SIZE(vs_events));
	}
}

static const struct event_handler meta_events[] = {
#if defined(CONFIG_BT_OBSERVER)
	EVENT_HANDLER(BT_HCI_EVT_LE_ADVERTISING_REPORT, bt_hci_le_adv_report,
		      sizeof(struct bt_hci_evt_le_advertising_report)),
#if defined(CONFIG_BT_SCAN_EXT_FILTER_POLICY)
	EVENT_HANDLER(BT_HCI_EVT_LE_DIRECT_ADV_REPORT, bt_hci_le_direct_adv_report,
		      sizeof(struct bt_hci_evt_le_direct_adv_report)),
#endif /* CONFIG_BT_SCAN_EXT_FILTER_POLICY */
#endif /* CONFIG_BT_OBSERVER */
#if defined(CONFIG_BT_CONN)
	EVENT_HANDLER(BT_HCI_EVT_LE_CONN_COMPLETE, le_legacy_conn_complete,
		      sizeof(struct bt_hci_evt_le_conn_complete)),
	EVENT_HANDLER(BT_HCI_EVT_LE_ENH_CONN_COMPLETE, le_enh_conn_complete,
		      sizeof(struct bt_hci_evt_le_enh_conn_complete)),
	EVENT_HANDLER(BT_HCI_EVT_LE_CONN_UPDATE_COMPLETE,
		      le_conn_update_complete,
		      sizeof(struct bt_hci_evt_le_conn_update_complete)),
	EVENT_HANDLER(BT_HCI_EVT_LE_REMOTE_FEAT_COMPLETE,
		      le_remote_feat_complete,
		      sizeof(struct bt_hci_evt_le_remote_feat_complete)),
	EVENT_HANDLER(BT_HCI_EVT_LE_CONN_PARAM_REQ, le_conn_param_req,
		      sizeof(struct bt_hci_evt_le_conn_param_req)),
#if defined(CONFIG_BT_DATA_LEN_UPDATE)
	EVENT_HANDLER(BT_HCI_EVT_LE_DATA_LEN_CHANGE, le_data_len_change,
		      sizeof(struct bt_hci_evt_le_data_len_change)),
#endif /* CONFIG_BT_DATA_LEN_UPDATE */
#if defined(CONFIG_BT_PHY_UPDATE)
	EVENT_HANDLER(BT_HCI_EVT_LE_PHY_UPDATE_COMPLETE,
		      le_phy_update_complete,
		      sizeof(struct bt_hci_evt_le_phy_update_complete)),
#endif /* CONFIG_BT_PHY_UPDATE */
#endif /* CONFIG_BT_CONN */
#if defined(CONFIG_BT_LE_ENCRYPTION)
	EVENT_HANDLER(BT_HCI_EVT_LE_LTK_REQUEST, le_ltk_request,
		      sizeof(struct bt_hci_evt_le_ltk_request)),
#endif /* CONFIG_BT_LE_ENCRYPTION */
#if defined(CONFIG_BT_EXT_ADV)
#if defined(CONFIG_BT_BROADCASTER)
	EVENT_HANDLER(BT_HCI_EVT_LE_ADV_SET_TERMINATED, bt_hci_le_adv_set_terminated,
		      sizeof(struct bt_hci_evt_le_adv_set_terminated)),
	EVENT_HANDLER(BT_HCI_EVT_LE_SCAN_REQ_RECEIVED, bt_hci_le_scan_req_received,
		      sizeof(struct bt_hci_evt_le_scan_req_received)),
#endif
#if defined(CONFIG_BT_OBSERVER)
	EVENT_HANDLER(BT_HCI_EVT_LE_SCAN_TIMEOUT, bt_hci_le_scan_timeout,
		      0),
	EVENT_HANDLER(BT_HCI_EVT_LE_EXT_ADVERTISING_REPORT, bt_hci_le_adv_ext_report,
		      sizeof(struct bt_hci_evt_le_ext_advertising_report)),
#endif /* defined(CONFIG_BT_OBSERVER) */
#if defined(CONFIG_BT_PER_ADV_SYNC)
	EVENT_HANDLER(BT_HCI_EVT_LE_PER_ADV_SYNC_ESTABLISHED,
		      bt_hci_le_per_adv_sync_established,
		      sizeof(struct bt_hci_evt_le_per_adv_sync_established)),
	EVENT_HANDLER(BT_HCI_EVT_LE_PER_ADVERTISING_REPORT, bt_hci_le_per_adv_report,
		      sizeof(struct bt_hci_evt_le_per_advertising_report)),
	EVENT_HANDLER(BT_HCI_EVT_LE_PER_ADV_SYNC_LOST, bt_hci_le_per_adv_sync_lost,
		      sizeof(struct bt_hci_evt_le_per_adv_sync_lost)),
#if defined(CONFIG_BT_PER_ADV_SYNC_TRANSFER_RECEIVER)
	EVENT_HANDLER(BT_HCI_EVT_LE_PAST_RECEIVED, bt_hci_le_past_received,
		      sizeof(struct bt_hci_evt_le_past_received)),
#endif /* CONFIG_BT_PER_ADV_SYNC_TRANSFER_RECEIVER */
#endif /* defined(CONFIG_BT_PER_ADV_SYNC) */
#endif /* defined(CONFIG_BT_EXT_ADV) */
#if defined(CONFIG_BT_ISO_UNICAST)
	EVENT_HANDLER(BT_HCI_EVT_LE_CIS_ESTABLISHED, hci_le_cis_established,
		      sizeof(struct bt_hci_evt_le_cis_established)),
	EVENT_HANDLER(BT_HCI_EVT_LE_CIS_ESTABLISHED_V2, hci_le_cis_established_v2,
		      sizeof(struct bt_hci_evt_le_cis_established_v2)),
#if defined(CONFIG_BT_ISO_PERIPHERAL)
	EVENT_HANDLER(BT_HCI_EVT_LE_CIS_REQ, hci_le_cis_req,
		      sizeof(struct bt_hci_evt_le_cis_req)),
#endif /* (CONFIG_BT_ISO_PERIPHERAL) */
#endif /* (CONFIG_BT_ISO_UNICAST) */
#if defined(CONFIG_BT_ISO_BROADCASTER)
	EVENT_HANDLER(BT_HCI_EVT_LE_BIG_COMPLETE,
		      hci_le_big_complete,
		      sizeof(struct bt_hci_evt_le_big_complete)),
	EVENT_HANDLER(BT_HCI_EVT_LE_BIG_TERMINATE,
		      hci_le_big_terminate,
		      sizeof(struct bt_hci_evt_le_big_terminate)),
#endif /* CONFIG_BT_ISO_BROADCASTER */
#if defined(CONFIG_BT_ISO_SYNC_RECEIVER)
	EVENT_HANDLER(BT_HCI_EVT_LE_BIG_SYNC_ESTABLISHED,
		      hci_le_big_sync_established,
		      sizeof(struct bt_hci_evt_le_big_sync_established)),
	EVENT_HANDLER(BT_HCI_EVT_LE_BIG_SYNC_LOST,
		      hci_le_big_sync_lost,
		      sizeof(struct bt_hci_evt_le_big_sync_lost)),
	EVENT_HANDLER(BT_HCI_EVT_LE_BIGINFO_ADV_REPORT,
		      bt_hci_le_biginfo_adv_report,
		      sizeof(struct bt_hci_evt_le_biginfo_adv_report)),
#endif /* CONFIG_BT_ISO_SYNC_RECEIVER */
#if defined(CONFIG_BT_DF_CONNECTIONLESS_CTE_RX)
	EVENT_HANDLER(BT_HCI_EVT_LE_CONNECTIONLESS_IQ_REPORT, bt_hci_le_df_connectionless_iq_report,
		      sizeof(struct bt_hci_evt_le_connectionless_iq_report)),
#endif /* CONFIG_BT_DF_CONNECTIONLESS_CTE_RX */
#if defined(CONFIG_BT_DF_CONNECTION_CTE_RX)
	EVENT_HANDLER(BT_HCI_EVT_LE_CONNECTION_IQ_REPORT, bt_hci_le_df_connection_iq_report,
		      sizeof(struct bt_hci_evt_le_connection_iq_report)),
#endif /* CONFIG_BT_DF_CONNECTION_CTE_RX */
#if defined(CONFIG_BT_DF_CONNECTION_CTE_REQ)
	EVENT_HANDLER(BT_HCI_EVT_LE_CTE_REQUEST_FAILED, bt_hci_le_df_cte_req_failed,
		      sizeof(struct bt_hci_evt_le_cte_req_failed)),
#endif /* CONFIG_BT_DF_CONNECTION_CTE_REQ */
#if defined(CONFIG_BT_TRANSMIT_POWER_CONTROL)
	EVENT_HANDLER(BT_HCI_EVT_LE_TRANSMIT_POWER_REPORT, bt_hci_le_transmit_power_report,
		      sizeof(struct bt_hci_evt_le_transmit_power_report)),
#endif /* CONFIG_BT_TRANSMIT_POWER_CONTROL */
#if defined(CONFIG_BT_PATH_LOSS_MONITORING)
	EVENT_HANDLER(BT_HCI_EVT_LE_PATH_LOSS_THRESHOLD, bt_hci_le_path_loss_threshold_event,
		      sizeof(struct bt_hci_evt_le_path_loss_threshold)),
#endif /* CONFIG_BT_PATH_LOSS_MONITORING */
#if defined(CONFIG_BT_SUBRATING)
	EVENT_HANDLER(BT_HCI_EVT_LE_SUBRATE_CHANGE, bt_hci_le_subrate_change_event,
		      sizeof(struct bt_hci_evt_le_subrate_change)),
#endif /* CONFIG_BT_SUBRATING */
#if defined(CONFIG_BT_SHORTER_CONNECTION_INTERVALS)
	EVENT_HANDLER(BT_HCI_EVT_LE_CONN_RATE_CHANGE, bt_hci_le_conn_rate_change_event,
		      sizeof(struct bt_hci_evt_le_conn_rate_change)),
#endif /* CONFIG_BT_SHORTER_CONNECTION_INTERVALS */
#if defined(CONFIG_BT_PER_ADV_SYNC_RSP)
	EVENT_HANDLER(BT_HCI_EVT_LE_PER_ADVERTISING_REPORT_V2, bt_hci_le_per_adv_report_v2,
		      sizeof(struct bt_hci_evt_le_per_advertising_report_v2)),
#if defined(CONFIG_BT_PER_ADV_SYNC_TRANSFER_RECEIVER)
	EVENT_HANDLER(BT_HCI_EVT_LE_PAST_RECEIVED_V2, bt_hci_le_past_received_v2,
		      sizeof(struct bt_hci_evt_le_past_received_v2)),
#endif /* CONFIG_BT_PER_ADV_SYNC_TRANSFER_RECEIVER */
	EVENT_HANDLER(BT_HCI_EVT_LE_PER_ADV_SYNC_ESTABLISHED_V2,
		      bt_hci_le_per_adv_sync_established_v2,
		      sizeof(struct bt_hci_evt_le_per_adv_sync_established_v2)),
#endif /* CONFIG_BT_PER_ADV_SYNC_RSP */
#if defined(CONFIG_BT_PER_ADV_RSP)
	EVENT_HANDLER(BT_HCI_EVT_LE_PER_ADV_SUBEVENT_DATA_REQUEST,
		      bt_hci_le_per_adv_subevent_data_request,
		      sizeof(struct bt_hci_evt_le_per_adv_subevent_data_request)),
	EVENT_HANDLER(BT_HCI_EVT_LE_PER_ADV_RESPONSE_REPORT, bt_hci_le_per_adv_response_report,
		      sizeof(struct bt_hci_evt_le_per_adv_response_report)),
#endif /* CONFIG_BT_PER_ADV_RSP */
#if defined(CONFIG_BT_CONN)
#if defined(CONFIG_BT_PER_ADV_RSP) || defined(CONFIG_BT_PER_ADV_SYNC_RSP)
	EVENT_HANDLER(BT_HCI_EVT_LE_ENH_CONN_COMPLETE_V2, le_enh_conn_complete_v2,
		      sizeof(struct bt_hci_evt_le_enh_conn_complete_v2)),
#endif /* CONFIG_BT_PER_ADV_RSP || CONFIG_BT_PER_ADV_SYNC_RSP */
#if defined(CONFIG_BT_LE_EXTENDED_FEAT_SET)
	EVENT_HANDLER(BT_HCI_EVT_LE_READ_ALL_REMOTE_FEAT_COMPLETE,
		      le_read_all_remote_feat_complete,
		      sizeof(struct bt_hci_evt_le_read_all_remote_feat_complete)),
#endif /* CONFIG_BT_LE_EXTENDED_FEAT_SET */
#if defined(CONFIG_BT_FRAME_SPACE_UPDATE)
	EVENT_HANDLER(BT_HCI_EVT_LE_FRAME_SPACE_UPDATE_COMPLETE,
		      le_frame_space_update_complete,
		      sizeof(struct bt_hci_evt_le_frame_space_update_complete)),
#endif /* CONFIG_BT_FRAME_SPACE_UPDATE */
#endif /* CONFIG_BT_CONN */
#if defined(CONFIG_BT_CHANNEL_SOUNDING)
	EVENT_HANDLER(BT_HCI_EVT_LE_CS_READ_REMOTE_SUPPORTED_CAPABILITIES_COMPLETE,
		      bt_hci_le_cs_read_remote_supported_capabilities_complete,
		      sizeof(struct bt_hci_evt_le_cs_read_remote_supported_capabilities_complete)),
	EVENT_HANDLER(BT_HCI_EVT_LE_CS_READ_REMOTE_SUPPORTED_CAPABILITIES_COMPLETE_V2,
		      bt_hci_le_cs_read_remote_supported_capabilities_complete_v2,
		      sizeof(
		      struct bt_hci_evt_le_cs_read_remote_supported_capabilities_complete_v2)),
	EVENT_HANDLER(BT_HCI_EVT_LE_CS_READ_REMOTE_FAE_TABLE_COMPLETE,
		      bt_hci_le_cs_read_remote_fae_table_complete,
		      sizeof(struct bt_hci_evt_le_cs_read_remote_fae_table_complete)),
	EVENT_HANDLER(BT_HCI_EVT_LE_CS_CONFIG_COMPLETE, bt_hci_le_cs_config_complete_event,
		      sizeof(struct bt_hci_evt_le_cs_config_complete)),
	EVENT_HANDLER(BT_HCI_EVT_LE_CS_SECURITY_ENABLE_COMPLETE,
		      bt_hci_le_cs_security_enable_complete,
		      sizeof(struct bt_hci_evt_le_cs_security_enable_complete)),
	EVENT_HANDLER(BT_HCI_EVT_LE_CS_PROCEDURE_ENABLE_COMPLETE,
		      bt_hci_le_cs_procedure_enable_complete,
		      sizeof(struct bt_hci_evt_le_cs_procedure_enable_complete)),
	EVENT_HANDLER(BT_HCI_EVT_LE_CS_SUBEVENT_RESULT,
		      bt_hci_le_cs_subevent_result,
		      sizeof(struct bt_hci_evt_le_cs_subevent_result)),
	EVENT_HANDLER(BT_HCI_EVT_LE_CS_SUBEVENT_RESULT_CONTINUE,
		      bt_hci_le_cs_subevent_result_continue,
		      sizeof(struct bt_hci_evt_le_cs_subevent_result_continue)),
#if defined(CONFIG_BT_CHANNEL_SOUNDING_TEST)
	EVENT_HANDLER(BT_HCI_EVT_LE_CS_TEST_END_COMPLETE,
		      bt_hci_le_cs_test_end_complete,
		      sizeof(struct bt_hci_evt_le_cs_test_end_complete)),
#endif /* CONFIG_BT_CHANNEL_SOUNDING_TEST */
#endif /* CONFIG_BT_CHANNEL_SOUNDING */

};

static void hci_le_meta_event(struct net_buf *buf)
{
	struct bt_hci_evt_le_meta_event *evt;

	evt = net_buf_pull_mem(buf, sizeof(*evt));

	LOG_DBG("subevent 0x%02x", evt->subevent);

	handle_event(evt->subevent, buf, meta_events, ARRAY_SIZE(meta_events));
}

static const struct event_handler normal_events[] = {
	EVENT_HANDLER(BT_HCI_EVT_VENDOR, hci_vendor_event,
		      sizeof(struct bt_hci_evt_vs)),
	EVENT_HANDLER(BT_HCI_EVT_LE_META_EVENT, hci_le_meta_event,
		      sizeof(struct bt_hci_evt_le_meta_event)),
#if defined(CONFIG_BT_CLASSIC)
	EVENT_HANDLER(BT_HCI_EVT_CONN_REQUEST, bt_hci_conn_req,
		      sizeof(struct bt_hci_evt_conn_request)),
	EVENT_HANDLER(BT_HCI_EVT_CONN_COMPLETE, bt_hci_conn_complete,
		      sizeof(struct bt_hci_evt_conn_complete)),
	EVENT_HANDLER(BT_HCI_EVT_PIN_CODE_REQ, bt_hci_pin_code_req,
		      sizeof(struct bt_hci_evt_pin_code_req)),
	EVENT_HANDLER(BT_HCI_EVT_LINK_KEY_NOTIFY, bt_hci_link_key_notify,
		      sizeof(struct bt_hci_evt_link_key_notify)),
	EVENT_HANDLER(BT_HCI_EVT_LINK_KEY_REQ, bt_hci_link_key_req,
		      sizeof(struct bt_hci_evt_link_key_req)),
	EVENT_HANDLER(BT_HCI_EVT_IO_CAPA_RESP, bt_hci_io_capa_resp,
		      sizeof(struct bt_hci_evt_io_capa_resp)),
	EVENT_HANDLER(BT_HCI_EVT_IO_CAPA_REQ, bt_hci_io_capa_req,
		      sizeof(struct bt_hci_evt_io_capa_req)),
	EVENT_HANDLER(BT_HCI_EVT_SSP_COMPLETE, bt_hci_ssp_complete,
		      sizeof(struct bt_hci_evt_ssp_complete)),
	EVENT_HANDLER(BT_HCI_EVT_USER_CONFIRM_REQ, bt_hci_user_confirm_req,
		      sizeof(struct bt_hci_evt_user_confirm_req)),
	EVENT_HANDLER(BT_HCI_EVT_USER_PASSKEY_NOTIFY,
		      bt_hci_user_passkey_notify,
		      sizeof(struct bt_hci_evt_user_passkey_notify)),
	EVENT_HANDLER(BT_HCI_EVT_USER_PASSKEY_REQ, bt_hci_user_passkey_req,
		      sizeof(struct bt_hci_evt_user_passkey_req)),
	EVENT_HANDLER(BT_HCI_EVT_INQUIRY_COMPLETE, bt_hci_inquiry_complete,
		      sizeof(struct bt_hci_evt_inquiry_complete)),
	EVENT_HANDLER(BT_HCI_EVT_INQUIRY_RESULT_WITH_RSSI,
		      bt_hci_inquiry_result_with_rssi,
		      sizeof(struct bt_hci_evt_inquiry_result_with_rssi)),
	EVENT_HANDLER(BT_HCI_EVT_EXTENDED_INQUIRY_RESULT,
		      bt_hci_extended_inquiry_result,
		      sizeof(struct bt_hci_evt_extended_inquiry_result)),
	EVENT_HANDLER(BT_HCI_EVT_REMOTE_NAME_REQ_COMPLETE,
		      bt_hci_remote_name_request_complete,
		      sizeof(struct bt_hci_evt_remote_name_req_complete)),
	EVENT_HANDLER(BT_HCI_EVT_AUTH_COMPLETE, bt_hci_auth_complete,
		      sizeof(struct bt_hci_evt_auth_complete)),
	EVENT_HANDLER(BT_HCI_EVT_REMOTE_FEATURES,
		      bt_hci_read_remote_features_complete,
		      sizeof(struct bt_hci_evt_remote_features)),
	EVENT_HANDLER(BT_HCI_EVT_REMOTE_EXT_FEATURES,
		      bt_hci_read_remote_ext_features_complete,
		      sizeof(struct bt_hci_evt_remote_ext_features)),
	EVENT_HANDLER(BT_HCI_EVT_ROLE_CHANGE, bt_hci_role_change,
		      sizeof(struct bt_hci_evt_role_change)),
	EVENT_HANDLER(BT_HCI_EVT_MAX_SLOTS_CHANGE, bt_hci_max_slots_change,
		      sizeof(struct bt_hci_evt_max_slots_change)),
	EVENT_HANDLER(BT_HCI_EVT_CONN_PKT_TYPE_CHANGED, bt_hci_conn_pkt_type_changed,
		      sizeof(struct bt_hci_evt_conn_pkt_type_changed)),
#if defined(CONFIG_BT_POWER_MODE_CONTROL)
	EVENT_HANDLER(BT_HCI_EVT_MODE_CHANGE, bt_hci_link_mode_change,
		      sizeof(struct bt_hci_evt_mode_change)),
#endif /* CONFIG_BT_POWER_MODE_CONTROL */
	EVENT_HANDLER(BT_HCI_EVT_SYNC_CONN_COMPLETE, bt_hci_synchronous_conn_complete,
		      sizeof(struct bt_hci_evt_sync_conn_complete)),
#endif /* CONFIG_BT_CLASSIC */
#if defined(CONFIG_BT_CONN)
	EVENT_HANDLER(BT_HCI_EVT_DISCONN_COMPLETE, hci_disconn_complete,
		      sizeof(struct bt_hci_evt_disconn_complete)),
#endif /* CONFIG_BT_CONN */
#if defined(CONFIG_BT_LE_ENCRYPTION) || defined(CONFIG_BT_CLASSIC)
	EVENT_HANDLER(BT_HCI_EVT_ENCRYPT_CHANGE, hci_encrypt_change,
		      sizeof(struct bt_hci_evt_encrypt_change)),
	EVENT_HANDLER(BT_HCI_EVT_ENCRYPT_KEY_REFRESH_COMPLETE,
		      hci_encrypt_key_refresh_complete,
		      sizeof(struct bt_hci_evt_encrypt_key_refresh_complete)),
#if defined(CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE)
	EVENT_HANDLER(BT_HCI_EVT_ENCRYPT_CHANGE_V3, hci_encrypt_change_v3,
		      sizeof(struct bt_hci_evt_encrypt_change_v3)),
	EVENT_HANDLER(BT_HCI_EVT_ENCRYPT_KEY_REFRESH_COMPLETE_V2,
		      hci_encrypt_key_refresh_complete_v2,
		      sizeof(struct bt_hci_evt_encrypt_key_refresh_complete_v2)),
#endif /* CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE */
#endif /* CONFIG_BT_LE_ENCRYPTION || CONFIG_BT_CLASSIC */
#if defined(CONFIG_BT_REMOTE_VERSION)
	EVENT_HANDLER(BT_HCI_EVT_REMOTE_VERSION_INFO,
		      bt_hci_evt_read_remote_version_complete,
		      sizeof(struct bt_hci_evt_remote_version_info)),
#endif /* CONFIG_BT_REMOTE_VERSION */
	EVENT_HANDLER(BT_HCI_EVT_HARDWARE_ERROR, hci_hardware_error,
		      sizeof(struct bt_hci_evt_hardware_error)),
};

#define BT_HCI_EVT_FLAG_RECV_PRIO BIT(0)
#define BT_HCI_EVT_FLAG_RECV      BIT(1)

/** @brief Get HCI event flags.
 *
 * Helper for the HCI driver to get HCI event flags that describes rules that.
 * must be followed.
 *
 * @param evt HCI event code.
 *
 * @return HCI event flags for the specified event.
 */
static inline uint8_t bt_hci_evt_get_flags(uint8_t evt)
{
	switch (evt) {
	case BT_HCI_EVT_DISCONN_COMPLETE:
		return BT_HCI_EVT_FLAG_RECV | BT_HCI_EVT_FLAG_RECV_PRIO;
		/* fallthrough */
#if defined(CONFIG_BT_CONN) || defined(CONFIG_BT_ISO)
	case BT_HCI_EVT_NUM_COMPLETED_PACKETS:
#if defined(CONFIG_BT_CONN)
	case BT_HCI_EVT_DATA_BUF_OVERFLOW:
		__fallthrough;
#endif /* defined(CONFIG_BT_CONN) */
#endif /* CONFIG_BT_CONN ||  CONFIG_BT_ISO */
	case BT_HCI_EVT_CMD_COMPLETE:
	case BT_HCI_EVT_CMD_STATUS:
		return BT_HCI_EVT_FLAG_RECV_PRIO;
	default:
		return BT_HCI_EVT_FLAG_RECV;
	}
}

static inline uint8_t bt_hci_le_subevent_get_flags(uint8_t subevent)
{
	switch (subevent) {
	case BT_HCI_EVT_LE_ENH_CONN_COMPLETE:
	case BT_HCI_EVT_LE_CONN_COMPLETE:
		return BT_HCI_EVT_FLAG_RECV | BT_HCI_EVT_FLAG_RECV_PRIO;
	default:
		return BT_HCI_EVT_FLAG_RECV;
	}
}

static void hci_event(struct net_buf *buf)
{
	struct bt_hci_evt_hdr *hdr;

	hdr = net_buf_pull_mem(buf, sizeof(*hdr));
	LOG_DBG("event 0x%02x", hdr->evt);

	if (hdr->evt == BT_HCI_EVT_LE_META_EVENT) {
		struct bt_hci_evt_le_meta_event *le_evt;

		le_evt = (struct bt_hci_evt_le_meta_event *)buf->data;

		BT_ASSERT(bt_hci_le_subevent_get_flags(le_evt->subevent) & BT_HCI_EVT_FLAG_RECV);
	} else {
		BT_ASSERT(bt_hci_evt_get_flags(hdr->evt) & BT_HCI_EVT_FLAG_RECV);
	}

	handle_event(hdr->evt, buf, normal_events, ARRAY_SIZE(normal_events));

	net_buf_unref(buf);
}

/* Pass the next queued command to the driver. The caller has taken the
 * command credit.
 */
static bool hci_core_send_cmd(void)
{
	k_spinlock_key_t key;
	struct net_buf *buf;
	sys_snode_t *node;
	int err;

	key = k_spin_lock(&bt_dev.cmd_lock);

	if (bt_dev.sent_cmd != NULL) {
		/* Not reachable, as the credit is only given while no
		 * command is outstanding, see cmd_credit_update(). Keep to
		 * one command at a time regardless, as the responses to the
		 * two commands could not be told apart.
		 */
		LOG_ERR("Uncleared pending sent_cmd");
		k_spin_unlock(&bt_dev.cmd_lock, key);
		return false;
	}

	/* The credit only wakes the sender up: a response may have set the
	 * allowed count to zero again since the credit was given.
	 */
	if (!cmd_allowed) {
		k_spin_unlock(&bt_dev.cmd_lock, key);
		return false;
	}

	/* The queue may have been purged since the caller checked it */
	node = cmd_admission_open() ? sys_slist_get(&bt_dev.cmd_tx_queue) : NULL;
	if (node == NULL) {
		k_spin_unlock(&bt_dev.cmd_lock, key);
		k_sem_give(&bt_dev.ncmd_sem);
		return false;
	}

	buf = CONTAINER_OF(node, struct net_buf, node);

	/* From here on, an operation can only be waited for, not cancelled */
	cmd_op_sent(buf);

	/* Restart the deadline before the driver gets the command, as the
	 * response may arrive before bt_send() returns.
	 */
	bt_dev.sent_cmd = net_buf_ref(buf);
	cmd_deadline_restart();

	k_spin_unlock(&bt_dev.cmd_lock, key);

	LOG_DBG("Sending command 0x%04x (buf %p) to driver", cmd(buf)->opcode, buf);

	err = bt_send(buf);
	if (err != 0) {
		LOG_ERR("Unable to send to driver (err %d)", err);

		/* The driver did not accept the command, so no response can
		 * follow: complete it and continue with the next one.
		 */
		if (cmd_sent_take(buf) != NULL) {
			/* Both references belong to the command engine again.
			 * The queue's reference is released first, so that the
			 * buffer is free before anyone is told of the failure.
			 */
			net_buf_unref(buf);
			cmd_complete_local(buf, -EIO);
		} else {
			net_buf_unref(buf);
		}

		bt_tx_irq_raise();
	}

	return true;
}

#if defined(CONFIG_BT_CONN)
#if defined(CONFIG_BT_ISO)
/* command FIFO + conn_change signal + MAX_CONN + ISO_MAX_CHAN */
#define EV_COUNT (2 + CONFIG_BT_MAX_CONN + CONFIG_BT_ISO_MAX_CHAN)
#else
/* command FIFO + conn_change signal + MAX_CONN */
#define EV_COUNT (2 + CONFIG_BT_MAX_CONN)
#endif /* CONFIG_BT_ISO */
#else
#if defined(CONFIG_BT_ISO)
/* command FIFO + conn_change signal + ISO_MAX_CHAN */
#define EV_COUNT (2 + CONFIG_BT_ISO_MAX_CHAN)
#else
/* command FIFO */
#define EV_COUNT 1
#endif /* CONFIG_BT_ISO */
#endif /* CONFIG_BT_CONN */

static void read_local_ver_complete(struct net_buf *buf)
{
	struct bt_hci_rp_read_local_version_info *rp = (void *)buf->data;

	LOG_DBG("status 0x%02x %s", rp->status, bt_hci_err_to_str(rp->status));

	bt_dev.hci_version = rp->hci_version;
	bt_dev.hci_revision = sys_le16_to_cpu(rp->hci_revision);
	bt_dev.lmp_version = rp->lmp_version;
	bt_dev.lmp_subversion = sys_le16_to_cpu(rp->lmp_subversion);
	bt_dev.manufacturer = sys_le16_to_cpu(rp->manufacturer);
}

static void read_le_features_complete(struct net_buf *buf)
{
	struct bt_hci_rp_le_read_local_features *rp = (void *)buf->data;

	LOG_DBG("status 0x%02x %s", rp->status, bt_hci_err_to_str(rp->status));

	memcpy(bt_dev.le.features, rp->features, sizeof(rp->features));
}

static void read_le_all_supported_features_complete(struct net_buf *buf)
{
	struct bt_hci_rp_le_read_all_local_supported_features *rp = (void *)buf->data;

	LOG_DBG("status 0x%02x %s", rp->status, bt_hci_err_to_str(rp->status));

	memcpy(bt_dev.le.features, rp->features, sizeof(bt_dev.le.features));
}

static int read_le_local_supported_features(void)
{
	struct net_buf *rsp;
	int err;

	/* Read Low Energy Supported Features */
	if (IS_ENABLED(CONFIG_BT_LE_EXTENDED_FEAT_SET) &&
	    bt_dev_cmd_supported(BT_DEV_CMD_LE_READ_ALL_LOCAL_SUPPORTED_FEATURES)) {
		err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_READ_ALL_LOCAL_SUPPORTED_FEATURES, NULL,
					   &rsp);
		if (err != 0) {
			return err;
		}

		read_le_all_supported_features_complete(rsp);
	} else {
		err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_READ_LOCAL_FEATURES, NULL,
					   &rsp);
		if (err != 0) {
			return err;
		}

		read_le_features_complete(rsp);
	}

	net_buf_unref(rsp);
	return 0;
}

#if defined(CONFIG_BT_CONN)
#if !defined(CONFIG_BT_CLASSIC)
static void read_buffer_size_complete(struct net_buf *buf)
{
	struct bt_hci_rp_read_buffer_size *rp = (void *)buf->data;
	uint16_t pkts;

	LOG_DBG("status 0x%02x %s", rp->status, bt_hci_err_to_str(rp->status));

	/* If LE-side has buffers we can ignore the BR/EDR values */
	if (bt_dev.le.acl_mtu) {
		return;
	}

	bt_dev.le.acl_mtu = sys_le16_to_cpu(rp->acl_max_len);
	pkts = sys_le16_to_cpu(rp->acl_max_num);

	LOG_DBG("ACL BR/EDR buffers: pkts %u mtu %u", pkts, bt_dev.le.acl_mtu);

	k_sem_init(&bt_dev.le.acl_pkts, pkts, pkts);
}
#endif /* !defined(CONFIG_BT_CLASSIC) */
#endif /* CONFIG_BT_CONN */

static void le_read_buffer_size_complete(struct net_buf *buf)
{
	struct bt_hci_rp_le_read_buffer_size *rp = (void *)buf->data;

	LOG_DBG("status 0x%02x %s", rp->status, bt_hci_err_to_str(rp->status));

#if defined(CONFIG_BT_CONN)
	uint16_t acl_mtu = sys_le16_to_cpu(rp->le_max_len);

	if (!acl_mtu || !rp->le_max_num) {
		return;
	}

	bt_dev.le.acl_mtu = acl_mtu;

	LOG_DBG("ACL LE buffers: pkts %u mtu %u", rp->le_max_num, bt_dev.le.acl_mtu);

	CHECK_NUM_OF_ACL_PKTS(rp->le_max_num);

	k_sem_init(&bt_dev.le.acl_pkts, rp->le_max_num, rp->le_max_num);
#endif /* CONFIG_BT_CONN */
}

static void read_buffer_size_v2_complete(struct net_buf *buf)
{
#if defined(CONFIG_BT_ISO)
	struct bt_hci_rp_le_read_buffer_size_v2 *rp = (void *)buf->data;

	LOG_DBG("status %u %s", rp->status, bt_hci_err_to_str(rp->status));

#if defined(CONFIG_BT_CONN)
	uint16_t acl_mtu = sys_le16_to_cpu(rp->acl_max_len);

	if (acl_mtu && rp->acl_max_num) {
		bt_dev.le.acl_mtu = acl_mtu;
		LOG_DBG("ACL LE buffers: pkts %u mtu %u", rp->acl_max_num, bt_dev.le.acl_mtu);

		k_sem_init(&bt_dev.le.acl_pkts, rp->acl_max_num, rp->acl_max_num);

		CHECK_NUM_OF_ACL_PKTS(rp->acl_max_num);
	}
#endif /* CONFIG_BT_CONN */

	uint16_t iso_mtu = sys_le16_to_cpu(rp->iso_max_len);

	if (!iso_mtu || !rp->iso_max_num) {
		LOG_ERR("ISO buffer size not set");
		return;
	}

	bt_dev.le.iso_mtu = iso_mtu;

	LOG_DBG("ISO buffers: pkts %u mtu %u", rp->iso_max_num, bt_dev.le.iso_mtu);

	k_sem_init(&bt_dev.le.iso_pkts, rp->iso_max_num, rp->iso_max_num);
	bt_dev.le.iso_limit = rp->iso_max_num;

	CHECK_NUM_OF_ISO_PKTS(rp->iso_max_num);
#endif /* CONFIG_BT_ISO */
}

static int le_set_host_feature(uint8_t bit_number, uint8_t bit_value)
{
	struct bt_hci_cp_le_set_host_feature *cp;
	struct net_buf *buf;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->bit_number = bit_number;
	cp->bit_value = bit_value;

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_HOST_FEATURE, net_buf_take_plain(&buf), NULL);
}

static void read_supported_commands_complete(struct net_buf *buf)
{
	struct bt_hci_rp_read_supported_commands *rp = (void *)buf->data;
	const uint8_t *cmds = rp->commands;

	LOG_DBG("status 0x%02x %s", rp->status, bt_hci_err_to_str(rp->status));

	atomic_set_bit_to(bt_dev.supported_commands, BT_DEV_CMD_WRITE_CONN_ACCEPT_TIMEOUT,
			  BT_CMD_TEST(cmds, 7, 3) != 0U);
	atomic_set_bit_to(bt_dev.supported_commands, BT_DEV_CMD_SET_CTL_TO_HOST_FLOW,
			  BT_CMD_TEST(cmds, 10, 5) != 0U);
	if (IS_ENABLED(CONFIG_BT_CLASSIC)) {
		atomic_set_bit_to(bt_dev.supported_commands, BT_DEV_CMD_READ_ENC_KEY_SIZE,
				  BT_CMD_TEST(cmds, 20, 4) != 0U);
	}
	atomic_set_bit_to(bt_dev.supported_commands, BT_DEV_CMD_LE_SET_HOST_CHAN_CLASSIF,
			  BT_CMD_TEST(cmds, 27, 3) != 0U);
	atomic_set_bit_to(bt_dev.supported_commands, BT_DEV_CMD_LE_RAND,
			  BT_CMD_TEST(cmds, 27, 7) != 0U);
	atomic_set_bit_to(bt_dev.supported_commands, BT_DEV_CMD_LE_READ_SUPP_STATES,
			  BT_CMD_LE_STATES(cmds) != 0U);
	atomic_set_bit_to(bt_dev.supported_commands, BT_DEV_CMD_LE_SET_PRIVACY_MODE,
			  BT_CMD_TEST(cmds, 39, 2) != 0U);
	atomic_set_bit_to(bt_dev.supported_commands, BT_DEV_CMD_LE_READ_BUFFER_SIZE_V2,
			  BT_CMD_TEST(cmds, 41, 5) != 0U);
	atomic_set_bit_to(bt_dev.supported_commands, BT_DEV_CMD_SET_MIN_ENCRYPTION_KEY_SIZE,
			  BT_CMD_TEST(cmds, 45, 7) != 0U);
	atomic_set_bit_to(bt_dev.supported_commands,
			  BT_DEV_CMD_LE_READ_ALL_LOCAL_SUPPORTED_FEATURES,
			  BT_READ_ALL_LOCAL_FEATURES_SUPPORTED(cmds) != 0U);
	atomic_set_bit_to(bt_dev.supported_commands,
			  BT_DEV_CMD_LE_CS_READ_LOCAL_SUPPORTED_CAPABILITIES_V2,
			  BT_LE_CS_READ_LOCAL_SUPPORTED_CAPABILITIES_V2_SUPPORTED(cmds) != 0U);
	atomic_set_bit_to(bt_dev.supported_commands, BT_DEV_CMD_LE_SET_DECISION_DATA,
			  BT_LE_SET_DECISION_DATA_SUPPORTED(cmds) != 0U);
	atomic_set_bit_to(bt_dev.supported_commands, BT_DEV_CMD_LE_SET_DECISION_INSTRUCTIONS,
			  BT_LE_SET_DECISION_INSTRUCTIONS_SUPPORTED(cmds) != 0U);
	atomic_set_bit_to(bt_dev.supported_commands, BT_DEV_CMD_SET_EVENT_MASK_PAGE_2,
			  BT_SET_EVENT_MASK_PAGE_2_SUPPORTED(cmds) != 0U);
	atomic_set_bit_to(bt_dev.supported_commands, BT_DEV_CMD_LE_START_ENCRYPTION_V2,
			  BT_LE_START_ENCRYPTION_V2_SUPPORTED(cmds) != 0U);
	if (IS_ENABLED(CONFIG_BT_VOICE_OVER_HCI)) {
		atomic_set_bit_to(bt_dev.supported_commands, BT_DEV_CMD_READ_SYNC_FLOW_ENABLE,
				  BT_HCI_READ_SYNC_FLOW_ENABLE_SUPPORTED(cmds) != 0U);
		atomic_set_bit_to(bt_dev.supported_commands, BT_DEV_CMD_WRITE_SYNC_FLOW_ENABLE,
				  BT_HCI_WRITE_SYNC_FLOW_ENABLE_SUPPORTED(cmds) != 0U);
	}
}

static void read_local_features_complete(struct net_buf *buf)
{
	struct bt_hci_rp_read_local_features *rp = (void *)buf->data;

	LOG_DBG("status 0x%02x %s", rp->status, bt_hci_err_to_str(rp->status));

	if (IS_ENABLED(CONFIG_BT_CLASSIC)) {
		/* The extended pages are read later, if at all: drop a previous Controller's */
		(void)memset(bt_dev.features, 0, sizeof(bt_dev.features));
	}

	memcpy(bt_dev.features[0], rp->features, sizeof(bt_dev.features[0]));
}

static void le_read_supp_states_complete(struct net_buf *buf)
{
	struct bt_hci_rp_le_read_supp_states *rp = (void *)buf->data;

	LOG_DBG("status 0x%02x %s", rp->status, bt_hci_err_to_str(rp->status));

	bt_dev.le.states = sys_get_le64(rp->le_states);
}

#if defined(CONFIG_BT_BROADCASTER)
static void le_read_maximum_adv_data_len_complete(struct net_buf *buf)
{
	struct bt_hci_rp_le_read_max_adv_data_len *rp = (void *)buf->data;

	LOG_DBG("status 0x%02x %s", rp->status, bt_hci_err_to_str(rp->status));

	bt_dev.le.max_adv_data_len = sys_le16_to_cpu(rp->max_adv_data_len);
}
#endif /* CONFIG_BT_BROADCASTER */

#if defined(CONFIG_BT_SMP)
static void le_read_resolving_list_size_complete(struct net_buf *buf)
{
	struct bt_hci_rp_le_read_rl_size *rp = (void *)buf->data;

	LOG_DBG("Resolving List size %u", rp->rl_size);

	bt_dev.le.rl_size = rp->rl_size;
}
#endif /* defined(CONFIG_BT_SMP) */

__maybe_unused static int set_conn_accept_timeout(uint16_t timeout)
{
	struct bt_hci_cp_write_conn_accept_timeout *cp;
	struct net_buf *buf;

	/* Leave the controller default in place when it does not claim the
	 * command.
	 */
	if (!bt_dev_cmd_supported(BT_DEV_CMD_WRITE_CONN_ACCEPT_TIMEOUT)) {
		return 0;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->conn_accept_timeout = sys_cpu_to_le16(timeout);

	return bt_hci_cmd_send_sync(BT_HCI_OP_WRITE_CONN_ACCEPT_TIMEOUT, net_buf_take_plain(&buf),
				    NULL);
}

static int common_init(void)
{
	struct net_buf *rsp;
	int err;

	if (!drv_quirk_no_reset()) {
		/* Send HCI_RESET */
		err = bt_hci_cmd_send_sync(BT_HCI_OP_RESET, NULL, NULL);
		if (err) {
			return err;
		}

		hci_reset_complete();
	}

	/* Read Local Supported Features */
	err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_LOCAL_FEATURES, NULL, &rsp);
	if (err) {
		return err;
	}
	read_local_features_complete(rsp);
	net_buf_unref(rsp);

	/* Read Local Version Information */
	err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_LOCAL_VERSION_INFO, NULL,
				   &rsp);
	if (err) {
		return err;
	}
	read_local_ver_complete(rsp);
	net_buf_unref(rsp);

	/* Read Local Supported Commands */
	err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_SUPPORTED_COMMANDS, NULL,
				   &rsp);
	if (err) {
		return err;
	}
	read_supported_commands_complete(rsp);
	net_buf_unref(rsp);

	if (IS_ENABLED(CONFIG_BT_HOST_CRYPTO)) {
		/* Initialize crypto for host */
		err = bt_crypto_init();
		if (err) {
			return err;
		}
	}

#if defined(CONFIG_BT_HCI_ACL_FLOW_CONTROL)
	err = set_flow_control();
	if (err) {
		return err;
	}
#endif /* CONFIG_BT_HCI_ACL_FLOW_CONTROL */

#if defined(CONFIG_BT_CONN_ACCEPT_TIMEOUT)
	err = set_conn_accept_timeout(CONFIG_BT_CONN_ACCEPT_TIMEOUT);
	if (err != 0) {
		return err;
	}
#endif /* CONFIG_BT_CONN_ACCEPT_TIMEOUT */

	return 0;
}

static int le_set_event_mask(void)
{
	struct bt_hci_cp_le_set_event_mask *cp_mask;
	struct net_buf *buf;
	uint64_t mask = 0U;

	/* Set LE event mask */
	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp_mask = net_buf_add(buf, sizeof(*cp_mask));

	mask |= BT_EVT_MASK_LE_ADVERTISING_REPORT;

	if (IS_ENABLED(CONFIG_BT_SCAN_EXT_FILTER_POLICY) &&
	    BT_FEAT_LE_EXT_SCAN(bt_dev.le.features)) {
		/* Only generated by a Controller that supports the Extended Scanner Filter
		 * Policies, and only while scanning with one of them.
		 */
		mask |= BT_EVT_MASK_LE_DIRECT_ADV_REPORT;
	}

	if (IS_ENABLED(CONFIG_BT_EXT_ADV) &&
	    BT_DEV_FEAT_LE_EXT_ADV(bt_dev.le.features)) {
		mask |= BT_EVT_MASK_LE_ADV_SET_TERMINATED;
		mask |= BT_EVT_MASK_LE_SCAN_REQ_RECEIVED;
		mask |= BT_EVT_MASK_LE_EXT_ADVERTISING_REPORT;
		mask |= BT_EVT_MASK_LE_SCAN_TIMEOUT;
		if (IS_ENABLED(CONFIG_BT_PER_ADV_SYNC)) {
			mask |= BT_EVT_MASK_LE_PER_ADV_SYNC_ESTABLISHED;
			mask |= BT_EVT_MASK_LE_PER_ADVERTISING_REPORT;
			mask |= BT_EVT_MASK_LE_PER_ADV_SYNC_LOST;
			mask |= BT_EVT_MASK_LE_PAST_RECEIVED;
		}
	}

	if (IS_ENABLED(CONFIG_BT_CONN)) {
		if ((IS_ENABLED(CONFIG_BT_SMP) &&
		     BT_FEAT_LE_PRIVACY(bt_dev.le.features)) ||
		    (IS_ENABLED(CONFIG_BT_EXT_ADV) &&
		     BT_DEV_FEAT_LE_EXT_ADV(bt_dev.le.features))) {
			/* C24:
			 * Mandatory if the LE Controller supports Connection
			 * State and either LE Feature (LL Privacy) or
			 * LE Feature (Extended Advertising) is supported, ...
			 */
			mask |= BT_EVT_MASK_LE_ENH_CONN_COMPLETE;
		} else {
			mask |= BT_EVT_MASK_LE_CONN_COMPLETE;
		}

		mask |= BT_EVT_MASK_LE_CONN_UPDATE_COMPLETE;
		mask |= BT_EVT_MASK_LE_REMOTE_FEAT_COMPLETE;

		if (BT_FEAT_LE_CONN_PARAM_REQ_PROC(bt_dev.le.features)) {
			mask |= BT_EVT_MASK_LE_CONN_PARAM_REQ;
		}

		if (IS_ENABLED(CONFIG_BT_DATA_LEN_UPDATE) &&
		    BT_FEAT_LE_DLE(bt_dev.le.features)) {
			mask |= BT_EVT_MASK_LE_DATA_LEN_CHANGE;
		}

		if (IS_ENABLED(CONFIG_BT_PHY_UPDATE) &&
		    (BT_FEAT_LE_PHY_2M(bt_dev.le.features) ||
		     BT_FEAT_LE_PHY_CODED(bt_dev.le.features))) {
			mask |= BT_EVT_MASK_LE_PHY_UPDATE_COMPLETE;
		}
		if (IS_ENABLED(CONFIG_BT_TRANSMIT_POWER_CONTROL)) {
			mask |= BT_EVT_MASK_LE_TRANSMIT_POWER_REPORTING;
		}

		if (IS_ENABLED(CONFIG_BT_PATH_LOSS_MONITORING)) {
			mask |= BT_EVT_MASK_LE_PATH_LOSS_THRESHOLD;
		}

		if (IS_ENABLED(CONFIG_BT_SUBRATING) &&
		    BT_FEAT_LE_CONN_SUBRATING(bt_dev.le.features)) {
			mask |= BT_EVT_MASK_LE_SUBRATE_CHANGE;
		}

		if (IS_ENABLED(CONFIG_BT_SHORTER_CONNECTION_INTERVALS) &&
		    BT_FEAT_LE_SHORTER_CONN_INTERVALS(bt_dev.le.features)) {
			mask |= BT_EVT_MASK_LE_CONN_RATE_CHANGE;
		}

		if (IS_ENABLED(CONFIG_BT_LE_EXTENDED_FEAT_SET) &&
		    BT_FEAT_LE_EXTENDED_FEAT_SET(bt_dev.le.features)) {
			mask |= BT_EVT_MASK_LE_READ_ALL_REMOTE_FEAT_COMPLETE;
		}

		if (IS_ENABLED(CONFIG_BT_FRAME_SPACE_UPDATE) &&
		    BT_FEAT_LE_FRAME_SPACE_UPDATE_SET(bt_dev.le.features)) {
			mask |= BT_EVT_MASK_LE_FRAME_SPACE_UPDATE_COMPLETE;
		}
	}

	if (IS_ENABLED(CONFIG_BT_LE_ENCRYPTION) &&
	    BT_FEAT_LE_ENCR(bt_dev.le.features)) {
		mask |= BT_EVT_MASK_LE_LTK_REQUEST;
	}

	/*
	 * Enable CIS events only if ISO connections are enabled and controller
	 * support them.
	 */
	if (IS_ENABLED(CONFIG_BT_ISO) &&
	    BT_FEAT_LE_CIS(bt_dev.le.features)) {
		mask |= BT_EVT_MASK_LE_CIS_ESTABLISHED;
		mask |= BT_EVT_MASK_LE_CIS_ESTABLISHED_V2;
		if (BT_FEAT_LE_CIS_PERIPHERAL(bt_dev.le.features)) {
			mask |= BT_EVT_MASK_LE_CIS_REQ;
		}
	}

	/* Enable BIS events for broadcaster and/or receiver */
	if (IS_ENABLED(CONFIG_BT_ISO) && BT_FEAT_LE_BIS(bt_dev.le.features)) {
		if (IS_ENABLED(CONFIG_BT_ISO_BROADCASTER) &&
		    BT_FEAT_LE_ISO_BROADCASTER(bt_dev.le.features)) {
			mask |= BT_EVT_MASK_LE_BIG_COMPLETE;
			mask |= BT_EVT_MASK_LE_BIG_TERMINATED;
		}
		if (IS_ENABLED(CONFIG_BT_ISO_SYNC_RECEIVER) &&
		    BT_FEAT_LE_SYNC_RECEIVER(bt_dev.le.features)) {
			mask |= BT_EVT_MASK_LE_BIG_SYNC_ESTABLISHED;
			mask |= BT_EVT_MASK_LE_BIG_SYNC_LOST;
			mask |= BT_EVT_MASK_LE_BIGINFO_ADV_REPORT;
		}
	}

	/* Enable IQ samples report events receiver */
	if (IS_ENABLED(CONFIG_BT_DF_CONNECTIONLESS_CTE_RX)) {
		mask |= BT_EVT_MASK_LE_CONNECTIONLESS_IQ_REPORT;
	}

	if (IS_ENABLED(CONFIG_BT_DF_CONNECTION_CTE_RX)) {
		mask |= BT_EVT_MASK_LE_CONNECTION_IQ_REPORT;
		mask |= BT_EVT_MASK_LE_CTE_REQUEST_FAILED;
	}

	if (IS_ENABLED(CONFIG_BT_PER_ADV_RSP)) {
		mask |= BT_EVT_MASK_LE_PER_ADV_SUBEVENT_DATA_REQ;
		mask |= BT_EVT_MASK_LE_PER_ADV_RESPONSE_REPORT;
	}

	if (IS_ENABLED(CONFIG_BT_PER_ADV_SYNC_RSP)) {
		mask |= BT_EVT_MASK_LE_PER_ADVERTISING_REPORT_V2;
		mask |= BT_EVT_MASK_LE_PER_ADV_SYNC_ESTABLISHED_V2;
		mask |= BT_EVT_MASK_LE_PAST_RECEIVED_V2;
	}

	if (IS_ENABLED(CONFIG_BT_CONN) &&
	    (IS_ENABLED(CONFIG_BT_PER_ADV_RSP) || IS_ENABLED(CONFIG_BT_PER_ADV_SYNC_RSP))) {
		mask |= BT_EVT_MASK_LE_ENH_CONN_COMPLETE_V2;
	}


	if (IS_ENABLED(CONFIG_BT_CHANNEL_SOUNDING) &&
	    BT_FEAT_LE_CHANNEL_SOUNDING(bt_dev.le.features)) {
		mask |= BT_EVT_MASK_LE_CS_READ_REMOTE_SUPPORTED_CAPABILITIES_COMPLETE;
		/* Only set v2 event mask if controller supports it; v1-only CS controllers
		 * may reject the Set Event Mask command if an unknown bit is set.
		 */
		if (bt_dev_cmd_supported(BT_DEV_CMD_LE_CS_READ_LOCAL_SUPPORTED_CAPABILITIES_V2)) {
			mask |= BT_EVT_MASK_LE_CS_READ_REMOTE_SUPPORTED_CAPABILITIES_COMPLETE_V2;
		}
		mask |= BT_EVT_MASK_LE_CS_READ_REMOTE_FAE_TABLE_COMPLETE;
		mask |= BT_EVT_MASK_LE_CS_CONFIG_COMPLETE;
		mask |= BT_EVT_MASK_LE_CS_SECURITY_ENABLE_COMPLETE;
		mask |= BT_EVT_MASK_LE_CS_PROCEDURE_ENABLE_COMPLETE;
		mask |= BT_EVT_MASK_LE_CS_SUBEVENT_RESULT;
		mask |= BT_EVT_MASK_LE_CS_SUBEVENT_RESULT_CONTINUE;
		mask |= BT_EVT_MASK_LE_CS_TEST_END_COMPLETE;
	}

	sys_put_le64(mask, cp_mask->events);
	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_EVENT_MASK, net_buf_take_plain(&buf), NULL);
}

static int le_init_iso(void)
{
	int err;
	struct net_buf *rsp;

	if (IS_ENABLED(CONFIG_BT_ISO_UNICAST)) {
		/* Set Connected Isochronous Streams - Host support */
		err = le_set_host_feature(BT_LE_FEAT_BIT_ISO_CHANNELS, 1);
		if (err) {
			return err;
		}
	}

	if (bt_dev_cmd_supported(BT_DEV_CMD_LE_READ_BUFFER_SIZE_V2)) {
		/* Read ISO Buffer Size V2 */
		err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_READ_BUFFER_SIZE_V2,
					   NULL, &rsp);
		if (err) {
			return err;
		}

		read_buffer_size_v2_complete(rsp);

		net_buf_unref(rsp);
	} else if (IS_ENABLED(CONFIG_BT_CONN_TX)) {
		if (IS_ENABLED(CONFIG_BT_ISO_TX)) {
			LOG_WRN("Read Buffer Size V2 command is not supported. "
				"No ISO TX buffers will be available");
		}

		/* Read LE Buffer Size in the case that we support ACL without TX ISO (e.g. if we
		 * only support ISO sync receiver).
		 */
		err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_READ_BUFFER_SIZE,
					   NULL, &rsp);
		if (err) {
			return err;
		}

		le_read_buffer_size_complete(rsp);

		net_buf_unref(rsp);
	}

	return 0;
}

/* Drop what a Controller used before this one reported about LE */
static void le_caps_clear(void)
{
	(void)memset(bt_dev.le.features, 0, sizeof(bt_dev.le.features));
	bt_dev.le.states = 0U;
#if defined(CONFIG_BT_CONN)
	bt_dev.le.acl_mtu = 0U;
#endif /* CONFIG_BT_CONN */
#if defined(CONFIG_BT_ISO)
	bt_dev.le.iso_mtu = 0U;
	bt_dev.le.iso_limit = 0U;
#endif /* CONFIG_BT_ISO */
#if defined(CONFIG_BT_BROADCASTER)
	bt_dev.le.max_adv_data_len = 0U;
#endif /* CONFIG_BT_BROADCASTER */
#if defined(CONFIG_BT_SMP)
	bt_dev.le.rl_size = 0U;
#endif /* CONFIG_BT_SMP */
}

static int le_init(void)
{
	struct bt_hci_cp_write_le_host_supp *cp_le;
	struct net_buf *buf, *rsp;
	int err;

	err = read_le_local_supported_features();
	if (err) {
		return err;
	}

	if (IS_ENABLED(CONFIG_BT_ISO) &&
	    BT_FEAT_LE_ISO(bt_dev.le.features)) {
		err = le_init_iso();
		if (err) {
			return err;
		}
	} else if (IS_ENABLED(CONFIG_BT_CONN)) {
		/* Read LE Buffer Size */
		err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_READ_BUFFER_SIZE,
					   NULL, &rsp);
		if (err) {
			return err;
		}

		le_read_buffer_size_complete(rsp);

		net_buf_unref(rsp);
	}

#if defined(CONFIG_BT_BROADCASTER)
	if (IS_ENABLED(CONFIG_BT_EXT_ADV) && BT_DEV_FEAT_LE_EXT_ADV(bt_dev.le.features)) {
		/* Read LE Max Adv Data Len */
		err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_READ_MAX_ADV_DATA_LEN, NULL, &rsp);
		if (err == 0) {
			le_read_maximum_adv_data_len_complete(rsp);
			net_buf_unref(rsp);
		} else if (err == -EIO) {
			LOG_WRN("Controller does not support 'LE_READ_MAX_ADV_DATA_LEN'. "
				"Assuming maximum length is 31 bytes.");
			bt_dev.le.max_adv_data_len = 31;
		} else {
			return err;
		}
	} else {
		bt_dev.le.max_adv_data_len = 31;
	}
#endif /* CONFIG_BT_BROADCASTER */

	if (BT_FEAT_BREDR(bt_dev.features)) {
		buf = bt_hci_cmd_alloc(K_FOREVER);
		if (!buf) {
			return -ENOBUFS;
		}

		cp_le = net_buf_add(buf, sizeof(*cp_le));

		/* Explicitly enable LE for dual-mode controllers */
		cp_le->le = 0x01;
		cp_le->simul = 0x00;
		err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_WRITE_LE_HOST_SUPP,
					   net_buf_take_plain(&buf), NULL);
		if (err) {
			return err;
		}
	}

	/* Read LE Supported States */
	if (bt_dev_cmd_supported(BT_DEV_CMD_LE_READ_SUPP_STATES)) {
		err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_READ_SUPP_STATES, NULL,
					   &rsp);
		if (err) {
			return err;
		}

		le_read_supp_states_complete(rsp);
		net_buf_unref(rsp);
	}

	if (IS_ENABLED(CONFIG_BT_CONN) &&
	    IS_ENABLED(CONFIG_BT_DATA_LEN_UPDATE) &&
	    IS_ENABLED(CONFIG_BT_AUTO_DATA_LEN_UPDATE) &&
	    BT_FEAT_LE_DLE(bt_dev.le.features)) {
		struct bt_hci_cp_le_write_default_data_len *cp;
		uint16_t tx_octets, tx_time;

		err = bt_hci_le_read_max_data_len(&tx_octets, &tx_time);
		if (err) {
			return err;
		}

		buf = bt_hci_cmd_alloc(K_FOREVER);
		if (!buf) {
			return -ENOBUFS;
		}

		cp = net_buf_add(buf, sizeof(*cp));
		cp->max_tx_octets = sys_cpu_to_le16(tx_octets);
		cp->max_tx_time = sys_cpu_to_le16(tx_time);

		err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_WRITE_DEFAULT_DATA_LEN,
					   net_buf_take_plain(&buf), NULL);
		if (err) {
			return err;
		}
	}

#if defined(CONFIG_BT_SMP)
	if (BT_FEAT_LE_PRIVACY(bt_dev.le.features)) {
#if defined(CONFIG_BT_PRIVACY)
		struct bt_hci_cp_le_set_rpa_timeout *cp;

		buf = bt_hci_cmd_alloc(K_FOREVER);
		if (!buf) {
			return -ENOBUFS;
		}

		cp = net_buf_add(buf, sizeof(*cp));
		cp->rpa_timeout = sys_cpu_to_le16(bt_dev.rpa_timeout);
		err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_RPA_TIMEOUT, net_buf_take_plain(&buf),
					   NULL);
		if (err) {
			return err;
		}
#endif /* defined(CONFIG_BT_PRIVACY) */

		err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_READ_RL_SIZE, NULL,
					   &rsp);
		if (err) {
			return err;
		}
		le_read_resolving_list_size_complete(rsp);
		net_buf_unref(rsp);
	}
#endif

#if defined(CONFIG_BT_DF)
	if (BT_FEAT_LE_CONNECTIONLESS_CTE_TX(bt_dev.le.features) ||
	    BT_FEAT_LE_CONNECTIONLESS_CTE_RX(bt_dev.le.features) ||
	    BT_FEAT_LE_RX_CTE(bt_dev.le.features)) {
		err = le_df_init();
		if (err) {
			return err;
		}
	}
#endif /* CONFIG_BT_DF */

	if (IS_ENABLED(CONFIG_BT_SUBRATING) &&
	    BT_FEAT_LE_CONN_SUBRATING(bt_dev.le.features)) {
		/* Connection Subrating (Host Support) */
		err = le_set_host_feature(BT_LE_FEAT_BIT_CONN_SUBRATING_HOST_SUPP, 1);
		if (err) {
			return err;
		}
	}

	if (IS_ENABLED(CONFIG_BT_CHANNEL_SOUNDING) &&
	    BT_FEAT_LE_CHANNEL_SOUNDING(bt_dev.le.features)) {
		err = le_set_host_feature(BT_LE_FEAT_BIT_CHANNEL_SOUNDING_HOST, 1);
		if (err) {
			return err;
		}
	}

	if (IS_ENABLED(CONFIG_BT_EXT_ADV_CODING_SELECTION) &&
	    IS_ENABLED(CONFIG_BT_OBSERVER) &&
	    BT_FEAT_LE_ADV_CODING_SEL(bt_dev.le.features)) {
		err = le_set_host_feature(BT_LE_FEAT_BIT_ADV_CODING_SEL_HOST, 1);
		if (err) {
			return err;
		}
	}

	if (IS_ENABLED(CONFIG_BT_SHORTER_CONNECTION_INTERVALS) &&
	    BT_FEAT_LE_SHORTER_CONN_INTERVALS(bt_dev.le.features)) {
		err = le_set_host_feature(BT_LE_FEAT_BIT_SHORTER_CONN_INTERVALS_HOST_SUPP, 1);
		if (err != 0) {
			return err;
		}
	}

	return  le_set_event_mask();
}

static int hci_read_buffer_size(void)
{
#if !defined(CONFIG_BT_CLASSIC) && defined(CONFIG_BT_CONN)
	struct net_buf *rsp;
	int err;

	if (bt_dev.le.acl_mtu) {
		return 0;
	}

	/* Use BR/EDR buffer size if LE reports zero buffers */
	err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_BUFFER_SIZE, NULL, &rsp);
	if (err) {
		return err;
	}

	read_buffer_size_complete(rsp);
	net_buf_unref(rsp);
#endif /* !CONFIG_BT_CLASSIC */

	return 0;
}

static int set_event_mask(void)
{
	struct bt_hci_cp_set_event_mask *ev;
	struct net_buf *buf;
	uint64_t mask = 0U;
	int err;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	ev = net_buf_add(buf, sizeof(*ev));

	if (IS_ENABLED(CONFIG_BT_CLASSIC) && BT_FEAT_BREDR(bt_dev.features)) {
		/* bt_br_init() enables Secure Simple Pairing and Extended
		 * Inquiry Response, so a Bluetooth 2.1 feature set is assumed
		 */
		mask |= BT_EVT_MASK_INQUIRY_COMPLETE;
		mask |= BT_EVT_MASK_CONN_COMPLETE;
		mask |= BT_EVT_MASK_CONN_REQUEST;
		mask |= BT_EVT_MASK_AUTH_COMPLETE;
		mask |= BT_EVT_MASK_REMOTE_NAME_REQ_COMPLETE;
		mask |= BT_EVT_MASK_REMOTE_FEATURES;
		mask |= BT_EVT_MASK_ROLE_CHANGE;
		mask |= BT_EVT_MASK_MAX_SLOTS_CHANGE;
		mask |= BT_EVT_MASK_CONN_PKT_TYPE_CHANGED;
#ifdef CONFIG_BT_POWER_MODE_CONTROL
		mask |= BT_EVT_MASK_MODE_CHANGE;
#endif /* CONFIG_BT_POWER_MODE_CONTROL */
		mask |= BT_EVT_MASK_PIN_CODE_REQ;
		mask |= BT_EVT_MASK_LINK_KEY_REQ;
		mask |= BT_EVT_MASK_LINK_KEY_NOTIFY;
		mask |= BT_EVT_MASK_INQUIRY_RESULT_WITH_RSSI;
		mask |= BT_EVT_MASK_REMOTE_EXT_FEATURES;
		mask |= BT_EVT_MASK_SYNC_CONN_COMPLETE;
		mask |= BT_EVT_MASK_EXTENDED_INQUIRY_RESULT;
		mask |= BT_EVT_MASK_IO_CAPA_REQ;
		mask |= BT_EVT_MASK_IO_CAPA_RESP;
		mask |= BT_EVT_MASK_USER_CONFIRM_REQ;
		mask |= BT_EVT_MASK_USER_PASSKEY_REQ;
		mask |= BT_EVT_MASK_SSP_COMPLETE;
		mask |= BT_EVT_MASK_USER_PASSKEY_NOTIFY;
	}

	mask |= BT_EVT_MASK_HARDWARE_ERROR;
	mask |= BT_EVT_MASK_DATA_BUFFER_OVERFLOW;

	if (bt_dev_le_supported()) {
		mask |= BT_EVT_MASK_LE_META_EVENT;
	}

	if (IS_ENABLED(CONFIG_BT_CONN)) {
		mask |= BT_EVT_MASK_DISCONN_COMPLETE;
		mask |= BT_EVT_MASK_REMOTE_VERSION_INFO;
	}

	if ((IS_ENABLED(CONFIG_BT_LE_ENCRYPTION) && BT_FEAT_LE_ENCR(bt_dev.le.features)) ||
	    (IS_ENABLED(CONFIG_BT_CLASSIC) && BT_FEAT_BREDR(bt_dev.features))) {
		mask |= BT_EVT_MASK_ENCRYPT_CHANGE;
		mask |= BT_EVT_MASK_ENCRYPT_KEY_REFRESH_COMPLETE;
	}

	sys_put_le64(mask, ev->events);
	err = bt_hci_cmd_send_sync(BT_HCI_OP_SET_EVENT_MASK, net_buf_take_plain(&buf), NULL);
	if (err != 0) {
		return err;
	}

	/* Enable the v3 and v2 encryption events. A Controller that does not support them ignores
	 * the bits (Core 7.0 Vol 4 Part E 7.3.69). Do not check for LE Enable Encryption [v2]: a
	 * Peripheral-only Controller may support the events without it.
	 */
	if (IS_ENABLED(CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE) &&
	    BT_FEAT_LE_ENCR(bt_dev.le.features) != 0U &&
	    bt_dev_cmd_supported(BT_DEV_CMD_SET_EVENT_MASK_PAGE_2)) {
		struct bt_hci_cp_set_event_mask_page_2 *ev2;

		buf = bt_hci_cmd_alloc(K_FOREVER);
		if (buf == NULL) {
			return -ENOBUFS;
		}

		ev2 = net_buf_add(buf, sizeof(*ev2));
		sys_put_le64(BT_EVT_MASK_ENCRYPT_CHANGE_V3 |
			     BT_EVT_MASK_ENCRYPT_KEY_REFRESH_COMPLETE_V2,
			     ev2->events_page_2);

		return bt_hci_cmd_send_sync(BT_HCI_OP_SET_EVENT_MASK_PAGE_2,
					    net_buf_take_plain(&buf), NULL);
	}

	return 0;
}

const char *bt_hci_get_ver_str(uint8_t core_version)
{
	static const char * const str[] = {
		"1.0b", "1.1", "1.2", "2.0", "2.1", "3.0", "4.0", "4.1", "4.2",
		"5.0", "5.1", "5.2", "5.3", "5.4", "6.0", "6.1", "6.2", "6.3", "7.0",
	};

	if (core_version < ARRAY_SIZE(str)) {
		return str[core_version];
	}

	return "unknown";
}

static void bt_dev_show_info(void)
{
	int i;

	LOG_INF("HCI transport: %s", BT_HCI_NAME);
	LOG_INF("Identity%s: %s", bt_dev.id_count > 1 ? "[0]" : "",
		bt_addr_le_str(&bt_dev.id_addr[0]));

	if (IS_ENABLED(CONFIG_BT_LOG_SNIFFER_INFO)) {
#if defined(CONFIG_BT_PRIVACY)
		uint8_t irk[16];

		sys_memcpy_swap(irk, bt_dev.irk[0], 16);
		LOG_INF("IRK%s: 0x%s", bt_dev.id_count > 1 ? "[0]" : "", bt_hex(irk, 16));
#endif
	}

	for (i = 1; i < bt_dev.id_count; i++) {
		LOG_INF("Identity[%d]: %s", i, bt_addr_le_str(&bt_dev.id_addr[i]));

		if (IS_ENABLED(CONFIG_BT_LOG_SNIFFER_INFO)) {
#if defined(CONFIG_BT_PRIVACY)
			uint8_t irk[16];

			sys_memcpy_swap(irk, bt_dev.irk[i], 16);
			LOG_INF("IRK[%d]: 0x%s", i, bt_hex(irk, 16));
#endif
		}
	}

	if (IS_ENABLED(CONFIG_BT_SMP) &&
	    IS_ENABLED(CONFIG_BT_LOG_SNIFFER_INFO)) {
		bt_keys_foreach_type(BT_KEYS_ALL, bt_keys_show_sniffer_info, NULL);
	}

	LOG_INF("HCI: version %s (0x%02x) revision 0x%04x, manufacturer 0x%04x",
		bt_hci_get_ver_str(bt_dev.hci_version), bt_dev.hci_version, bt_dev.hci_revision,
		bt_dev.manufacturer);
	LOG_INF("LMP: version %s (0x%02x) subver 0x%04x", bt_hci_get_ver_str(bt_dev.lmp_version),
		bt_dev.lmp_version, bt_dev.lmp_subversion);
}

#if defined(CONFIG_BT_HCI_VS)
static const char *vs_hw_platform(uint16_t platform)
{
	static const char * const plat_str[] = {
		"reserved", "Intel Corporation", "Nordic Semiconductor",
		"NXP Semiconductors", "Espressif Systems"
	};

	if (platform < ARRAY_SIZE(plat_str)) {
		return plat_str[platform];
	}

	return "unknown";
}

static const char *vs_hw_variant(uint16_t platform, uint16_t variant)
{
#if defined(CONFIG_SOC_FAMILY_NORDIC_NRF)
	static const char * const nordic_str[] = {
		"reserved", "nRF51x", "nRF52x", "nRF53x", "nRF54Hx", "nRF54Lx", "nRF71x"
	};

	if (platform == BT_HCI_VS_HW_PLAT_NORDIC && variant < ARRAY_SIZE(nordic_str)) {
		return nordic_str[variant];
	}
#endif
#if defined(CONFIG_SOC_FAMILY_ESPRESSIF)
	static const char *const esp32_str[] = {"reserved",  "ESP32",    "ESP32-S3", "ESP32-C2",
						"ESP32-C3",  "ESP32-C6", "ESP32-H2", "ESP32-C5",
						"ESP32-C61", "ESP32-S31"};

	if (platform == BT_HCI_VS_HW_PLAT_ESPRESSIF && variant < ARRAY_SIZE(esp32_str)) {
		return esp32_str[variant];
	}
#endif
	ARG_UNUSED(platform);
	ARG_UNUSED(variant);

	return "unknown";
}

static const char *vs_fw_variant(uint8_t variant)
{
	static const char * const var_str[] = {
		"Standard Bluetooth controller",
		"Vendor specific Bluetooth Controller",
		"Firmware loader",
		"Rescue image",
	};

	/* The Zephyr controller responds with the standard variant and The
	 * Linux Foundation company identifier.
	 */
	if (variant == BT_HCI_VS_FW_VAR_STANDARD_CTLR && bt_dev.manufacturer == BT_COMP_ID_LF) {
		return "Zephyr Bluetooth Controller";
	}

	if (variant < ARRAY_SIZE(var_str)) {
		return var_str[variant];
	}

	return "unknown";
}

static void hci_vs_init(void)
{
	union {
		struct bt_hci_rp_vs_read_version_info *info;
		struct bt_hci_rp_vs_read_supported_commands *cmds;
		struct bt_hci_rp_vs_read_supported_features *feat;
	} rp;
	struct net_buf *rsp;
	int err;

	/* If heuristics is enabled, try to guess HCI VS support by looking
	 * at the HCI version and identity address. We haven't set any addresses
	 * at this point. So we need to read the public address.
	 */
	if (IS_ENABLED(CONFIG_BT_HCI_VS_EXT_DETECT)) {
		bt_addr_le_t addr;

		if ((bt_dev.hci_version < BT_HCI_VERSION_5_0) ||
		    bt_id_read_public_addr(&addr)) {
			LOG_WRN("Controller doesn't seem to support "
				"Zephyr vendor HCI");
			return;
		}
	}

	err = bt_hci_cmd_send_sync(BT_HCI_OP_VS_READ_VERSION_INFO, NULL, &rsp);
	if (err) {
		LOG_WRN("Vendor HCI extensions not available");
		return;
	}

	if (IS_ENABLED(CONFIG_BT_HCI_VS_EXT_DETECT) &&
	    rsp->len != sizeof(struct bt_hci_rp_vs_read_version_info)) {
		LOG_WRN("Invalid Vendor HCI extensions");
		net_buf_unref(rsp);
		return;
	}

	rp.info = (void *)rsp->data;
	LOG_INF("HW Platform: %s (0x%04x)", vs_hw_platform(sys_le16_to_cpu(rp.info->hw_platform)),
		sys_le16_to_cpu(rp.info->hw_platform));
	LOG_INF("HW Variant: %s (0x%04x)",
		vs_hw_variant(sys_le16_to_cpu(rp.info->hw_platform),
			      sys_le16_to_cpu(rp.info->hw_variant)),
		sys_le16_to_cpu(rp.info->hw_variant));
	LOG_INF("Controller: %s (0x%02x) manufacturer 0x%04x Version %u.%u Build %u",
		vs_fw_variant(rp.info->fw_variant), rp.info->fw_variant, bt_dev.manufacturer,
		rp.info->fw_version, sys_le16_to_cpu(rp.info->fw_revision),
		sys_le32_to_cpu(rp.info->fw_build));

	net_buf_unref(rsp);

	err = bt_hci_cmd_send_sync(BT_HCI_OP_VS_READ_SUPPORTED_COMMANDS,
				   NULL, &rsp);
	if (err) {
		LOG_WRN("Failed to read supported vendor commands");
		return;
	}

	if (IS_ENABLED(CONFIG_BT_HCI_VS_EXT_DETECT) &&
	    rsp->len != sizeof(struct bt_hci_rp_vs_read_supported_commands)) {
		LOG_WRN("Invalid Vendor HCI extensions");
		net_buf_unref(rsp);
		return;
	}

	rp.cmds = (void *)rsp->data;
	memcpy(bt_dev.vs_commands, rp.cmds->commands, BT_DEV_VS_CMDS_MAX);
	net_buf_unref(rsp);
}

static int hci_vs_write_bd_addr(bt_addr_t *bdaddr)
{
	struct bt_hci_cp_vs_write_bd_addr *cp;
	struct net_buf *buf;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	bt_addr_copy(&cp->bdaddr, bdaddr);

	return bt_hci_cmd_send_sync(BT_HCI_OP_VS_WRITE_BD_ADDR, net_buf_take_plain(&buf), NULL);
}
#endif /* CONFIG_BT_HCI_VS */

static int hci_init(void)
{
	int err;

#if defined(CONFIG_BT_HCI_SETUP)
	struct bt_hci_setup_params setup_params = { 0 };

	bt_addr_copy(&setup_params.public_addr, BT_ADDR_ANY);
#if defined(CONFIG_BT_HCI_SET_PUBLIC_ADDR)
	if (bt_dev.id_count > 0 && bt_dev.id_addr[BT_ID_DEFAULT].type == BT_ADDR_LE_PUBLIC) {
		bt_addr_copy(&setup_params.public_addr, &bt_dev.id_addr[BT_ID_DEFAULT].a);
	}
#endif /* defined(CONFIG_BT_HCI_SET_PUBLIC_ADDR) */

	err = bt_hci_setup(bt_dev.hci, &setup_params);
	if (err && err != -ENOSYS) {
		return err;
	}
#endif /* defined(CONFIG_BT_HCI_SETUP) */

	err = common_init();
	if (err) {
		return err;
	}

	if (IS_ENABLED(CONFIG_BT_CLASSIC)) {
		/* le_init() sets only what the Controller reports. LE-only builds keep their
		 * size by not clearing the rest.
		 */
		le_caps_clear();
	}

	if (BT_FEAT_LE(bt_dev.features)) {
		err = le_init();
		if (err != 0) {
			return err;
		}
	} else if (IS_ENABLED(CONFIG_BT_CLASSIC) && BT_FEAT_BREDR(bt_dev.features)) {
		/* Controller is BR/EDR-only; skip LE initialization */
	} else {
		LOG_ERR("Controller has no usable transport");
		return -ENODEV;
	}

	if (BT_FEAT_BREDR(bt_dev.features)) {
		if (IS_ENABLED(CONFIG_BT_CLASSIC)) {
			err = bt_br_init();
		} else if (IS_ENABLED(CONFIG_BT_CONN)) {
			err = hci_read_buffer_size();
		}
		if (err) {
			return err;
		}
	}
#if defined(CONFIG_BT_CONN)
	else if (!bt_dev.le.acl_mtu) {
		LOG_ERR("ACL BR/EDR buffers not initialized");
		return -EIO;
	}
#endif

	err = set_event_mask();
	if (err) {
		return err;
	}

#if defined(CONFIG_BT_HCI_VS)
	hci_vs_init();

	if (bt_dev.id_count > 0U && bt_dev.id_addr[BT_ID_DEFAULT].type == BT_ADDR_LE_PUBLIC) {
		if (BT_VS_CMD_WRITE_BD_ADDR(bt_dev.vs_commands)) {
			err = hci_vs_write_bd_addr(&bt_dev.id_addr[BT_ID_DEFAULT].a);
			if (err != 0) {
				return err;
			}
		} else if (!IS_ENABLED(CONFIG_BT_HCI_SET_PUBLIC_ADDR)) {
			return -ENOTSUP;
		}
	}
#endif
	err = bt_id_init();
	if (err) {
		return err;
	}

	return 0;
}

int bt_send(struct net_buf *buf)
{
	/* Only peek at the type, since it needs to be retained for bt_hci_send() */
	uint8_t type = buf->data[0];

	LOG_DBG("buf %p len %u type %u", buf, buf->len, type);

	return bt_hci_send(bt_dev.hci, buf);
}

#if defined(CONFIG_BT_CONN)
static void le_conn_complete_prio(uint8_t role)
{
	if (IS_ENABLED(CONFIG_BT_PERIPHERAL) &&
	    role == BT_HCI_ROLE_PERIPHERAL &&
	    !(IS_ENABLED(CONFIG_BT_EXT_ADV) &&
	      BT_DEV_FEAT_LE_EXT_ADV(bt_dev.le.features))) {
		struct bt_le_ext_adv *adv = bt_le_adv_lookup_legacy();
		/* Clear advertising even if we are not able to add connection
		 * object to keep host in sync with controller state.
		 */
		atomic_clear_bit(adv->flags, BT_ADV_ENABLED);
		bt_le_lim_adv_cancel_timeout(adv);
	}
}

static void le_legacy_conn_complete_prio(struct net_buf *buf)
{
	struct bt_hci_evt_le_conn_complete *evt = (void *)buf->data;

	le_conn_complete_prio(evt->role);
}

static void le_enh_conn_complete_prio(struct net_buf *buf)
{
	struct bt_hci_evt_le_enh_conn_complete *evt =
		(struct bt_hci_evt_le_enh_conn_complete *)buf->data;

	le_conn_complete_prio(evt->role);
}
#endif

static const struct event_handler meta_prio_events[] = {
#if defined(CONFIG_BT_CONN)
	EVENT_HANDLER(BT_HCI_EVT_LE_CONN_COMPLETE, le_legacy_conn_complete_prio,
		      sizeof(struct bt_hci_evt_le_conn_complete)),
	EVENT_HANDLER(BT_HCI_EVT_LE_ENH_CONN_COMPLETE, le_enh_conn_complete_prio,
		      sizeof(struct bt_hci_evt_le_enh_conn_complete)),
#endif /* CONFIG_BT_CONN */
};

static void hci_le_meta_prio_event(struct net_buf *buf)
{
	struct bt_hci_evt_le_meta_event *evt;

	evt = net_buf_pull_mem(buf, sizeof(*evt));

	LOG_DBG("subevent 0x%02x", evt->subevent);

	handle_event(evt->subevent, buf, meta_prio_events, ARRAY_SIZE(meta_prio_events));
}

static const struct event_handler prio_events[] = {
	EVENT_HANDLER(BT_HCI_EVT_CMD_COMPLETE, hci_cmd_complete,
		      sizeof(struct bt_hci_evt_cmd_complete)),
	EVENT_HANDLER(BT_HCI_EVT_CMD_STATUS, hci_cmd_status,
		      sizeof(struct bt_hci_evt_cmd_status)),
#if defined(CONFIG_BT_CONN)
	EVENT_HANDLER(BT_HCI_EVT_DATA_BUF_OVERFLOW,
		      hci_data_buf_overflow,
		      sizeof(struct bt_hci_evt_data_buf_overflow)),
	EVENT_HANDLER(BT_HCI_EVT_DISCONN_COMPLETE, hci_disconn_complete_prio,
		      sizeof(struct bt_hci_evt_disconn_complete)),
#endif /* CONFIG_BT_CONN */
#if defined(CONFIG_BT_CONN_TX)
	EVENT_HANDLER(BT_HCI_EVT_NUM_COMPLETED_PACKETS,
		      hci_num_completed_packets,
		      sizeof(struct bt_hci_evt_num_completed_packets)),
#endif /* CONFIG_BT_CONN_TX */
	EVENT_HANDLER(BT_HCI_EVT_LE_META_EVENT, hci_le_meta_prio_event,
	      sizeof(struct bt_hci_evt_le_meta_event)),
};

static void hci_event_prio(struct net_buf *buf)
{
	struct net_buf_simple_state state;
	struct bt_hci_evt_hdr *hdr;
	uint8_t evt_flags;

	net_buf_simple_save(&buf->b, &state);

	/* Remove buffer type byte */
	net_buf_pull(buf, 1);

	hdr = net_buf_pull_mem(buf, sizeof(*hdr));

	if (hdr->evt == BT_HCI_EVT_LE_META_EVENT) {
		struct bt_hci_evt_le_meta_event *le_evt;

		le_evt = (struct bt_hci_evt_le_meta_event *)buf->data;

		evt_flags = bt_hci_le_subevent_get_flags(le_evt->subevent);
	} else {
		evt_flags = bt_hci_evt_get_flags(hdr->evt);
	}

	BT_ASSERT(evt_flags & BT_HCI_EVT_FLAG_RECV_PRIO);

	handle_event(hdr->evt, buf, prio_events, ARRAY_SIZE(prio_events));

	if (evt_flags & BT_HCI_EVT_FLAG_RECV) {
		net_buf_simple_restore(&buf->b, &state);
	} else {
		net_buf_unref(buf);
	}
}

/* Whether bt_disable() is tearing down low-priority RX processing, meaning
 * that RX packets must no longer be queued or dispatched. Not true after a
 * failed disable, which clears BT_DEV_DISABLING again.
 */
static bool rx_teardown_active(void)
{
	return atomic_test_bit(bt_dev.flags, BT_DEV_DISABLING) &&
	       !atomic_test_bit(bt_dev.flags, BT_DEV_READY);
}

static struct net_buf *rx_queue_get(void)
{
	k_spinlock_key_t key = k_spin_lock(&bt_dev.rx_lock);
	sys_snode_t *node = sys_slist_get(&bt_dev.rx_queue);

	k_spin_unlock(&bt_dev.rx_lock, key);

	return (node != NULL) ? CONTAINER_OF(node, struct net_buf, node) : NULL;
}

static void rx_queue_put(struct net_buf *buf)
{
	k_spinlock_key_t key;

	if (rx_teardown_active()) {
		net_buf_unref(buf);
		return;
	}

	key = k_spin_lock(&bt_dev.rx_lock);

	if (is_queued_acl(buf) && bt_dev.rx_discard == RX_DISCARD(queued_acl_handle(buf))) {
		if (!queued_acl_is_start(buf)) {
			k_spin_unlock(&bt_dev.rx_lock, key);
			net_buf_unref(buf);
			return;
		}

		bt_dev.rx_discard = 0U;
	}

	sys_slist_append(&bt_dev.rx_queue, &net_buf_take(&buf)->node);
	k_spin_unlock(&bt_dev.rx_lock, key);

	const int err = bt_work_submit(&rx_work);

	if (err < 0) {
		LOG_ERR("Could not submit rx_work: %d", err);
	}
}

static int bt_recv_unsafe(struct net_buf *buf)
{
	/* Don't pull the type, since we still need it in the rx queue */
	uint8_t type = buf->data[0];

	LOG_DBG("buf %p len %u", buf, buf->len);

	switch (type) {
#if defined(CONFIG_BT_CONN)
	case BT_HCI_H4_ACL:
		rx_queue_put(buf);
		return 0;
#endif /* BT_CONN */
	case BT_HCI_H4_EVT:
	{
		struct bt_hci_evt_hdr *hdr;
		uint8_t evt_flags;

		if (buf->len < sizeof(*hdr) + 1) {
			LOG_ERR("Invalid HCI event size (%u)", buf->len);
			net_buf_unref(buf);
			return 0;
		}

		hdr = (void *)(buf->data + 1);

		if (hdr->evt == BT_HCI_EVT_LE_META_EVENT) {
			struct bt_hci_evt_le_meta_event *le_evt;

			if (buf->len < sizeof(*hdr) + 1 + sizeof(*le_evt)) {
				LOG_ERR("Invalid LE meta event size (%u)", buf->len);
				net_buf_unref(buf);
				return 0;
			}

			le_evt = (struct bt_hci_evt_le_meta_event *)&buf->data[sizeof(*hdr) + 1];

			evt_flags = bt_hci_le_subevent_get_flags(le_evt->subevent);
		} else {
			evt_flags = bt_hci_evt_get_flags(hdr->evt);
		}

		if (evt_flags & BT_HCI_EVT_FLAG_RECV_PRIO) {
			hci_event_prio(buf);
		}

		if (evt_flags & BT_HCI_EVT_FLAG_RECV) {
			rx_queue_put(buf);
		}

		return 0;
	}
#if defined(CONFIG_BT_ISO)
	case BT_HCI_H4_ISO:
		rx_queue_put(buf);
		return 0;
#endif /* CONFIG_BT_ISO */
#if defined(CONFIG_BT_VOICE_OVER_HCI)
	case BT_HCI_H4_SCO:
		rx_queue_put(buf);
		return 0;
#endif /* CONFIG_BT_VOICE_OVER_HCI */
	default:
		LOG_ERR("Invalid buf type %u", type);
		return -EINVAL;
	}
}

static int bt_recv(const struct device *dev, struct net_buf *buf)
{
	ARG_UNUSED(dev);
	int err;

	/* A driver delivers a packet that lies within its buffer and starts with
	 * its type. The ACL and ISO reassembly append to the buffer of a first
	 * fragment and rely on net_buf_tailroom(), which wraps around when len
	 * exceeds the capacity.
	 */
	__ASSERT(net_buf_is_valid(buf) && buf->len > 0U,
		 "Invalid RX buffer from the HCI driver (len %u size %u)", buf->len, buf->size);

	if (atomic_test_bit(bt_dev.flags, BT_DEV_ENABLING)) {
		atomic_set_bit(bt_dev.flags, BT_DEV_CTLR_RX);
	}

	k_sched_lock();
	err = bt_recv_unsafe(buf);
	k_sched_unlock();

	return err;
}

/* Complete the enable transition started by bt_enable(), whatever its
 * outcome: BT_DEV_ENABLING is cleared in every case, so that bt_enable()
 * and bt_disable() can be called again, while the stack is marked ready
 * only when the initialization succeeded. Called once per transition,
 * either from bt_init() or, when the identity comes from settings, from
 * the settings commit handler.
 */
void bt_finalize_init(int err)
{
	if (!atomic_test_bit(bt_dev.flags, BT_DEV_ENABLING)) {
		return;
	}

	if (err == 0) {
		if (IS_ENABLED(CONFIG_BT_OBSERVER)) {
			bt_scan_reset();
		}

		bt_dev_show_info();

		/* Publish BT_DEV_READY before clearing BT_DEV_ENABLING, so that
		 * bt_disable() always finds the stack either still enabling or
		 * ready, never in between.
		 */
		atomic_set_bit(bt_dev.flags, BT_DEV_READY);
	}

	atomic_clear_bit(bt_dev.flags, BT_DEV_ENABLING);
}

static int bt_init(void)
{
	int err;

	err = hci_init();
	if (err) {
		goto done;
	}

	if (IS_ENABLED(CONFIG_BT_CONN)) {
		err = bt_conn_init();
		if (err) {
			goto done;
		}
	}

	if (IS_ENABLED(CONFIG_BT_ISO)) {
		err = bt_conn_iso_init();
		if (err) {
			goto done;
		}
	}

	if (IS_ENABLED(CONFIG_BT_SETTINGS)) {
		if (!bt_dev.id_count) {
			LOG_INF("No ID address. App must call settings_load()");
			return 0;
		}

		atomic_set_bit(bt_dev.flags, BT_DEV_PRESET_ID);
	}

done:
	bt_finalize_init(err);
	return err;
}

static void init_work(struct k_work *work)
{
	int err;

	err = bt_init();
	if (ready_cb) {
		ready_cb(err);
	}
}

static void rx_work_handler(struct k_work *work)
{
	uint8_t type;
	int err;

	struct net_buf *buf;

	LOG_DBG("Getting net_buf from queue");
	buf = rx_queue_get();
	if (!buf) {
		return;
	}

	if (rx_teardown_active()) {
		/* Drop the packet rather than dispatch it towards a transport
		 * that is being torn down. No need to resubmit the work:
		 * bt_disable() purges whatever remains on the queue.
		 */
		net_buf_unref(buf);
		return;
	}

	type = net_buf_pull_u8(buf);

	LOG_DBG("buf %p type %u len %u", buf, type, buf->len);

	switch (type) {
#if defined(CONFIG_BT_CONN)
	case BT_HCI_H4_ACL:
	case H4_ACL_AFTER_LOSS:
		hci_acl(buf, type == H4_ACL_AFTER_LOSS);
		break;
#endif /* CONFIG_BT_CONN */
#if defined(CONFIG_BT_ISO)
	case BT_HCI_H4_ISO:
		hci_iso(buf);
		break;
#endif /* CONFIG_BT_ISO */
#if defined(CONFIG_BT_VOICE_OVER_HCI)
	case BT_HCI_H4_SCO:
		hci_sco(buf);
		break;
#endif /* CONFIG_BT_VOICE_OVER_HCI */
	case BT_HCI_H4_EVT:
		hci_event(buf);
		break;
	default:
		LOG_ERR("Unknown buf type %u", type);
		net_buf_unref(buf);
		break;
	}

	/* Schedule the work handler to be executed again if there are
	 * additional items in the queue. This allows for other users of the
	 * work queue to get a chance at running, which wouldn't be possible if
	 * we used a while() loop with a k_yield() statement.
	 */
	if (!sys_slist_is_empty(&bt_dev.rx_queue)) {
		err = bt_work_submit(&rx_work);
		if (err < 0) {
			LOG_ERR("Could not submit rx_work: %d", err);
		}
	}
}

#if defined(CONFIG_BT_TESTING) && defined(CONFIG_BT_ISO)
void bt_testing_set_iso_mtu(uint16_t mtu)
{
	bt_dev.le.iso_mtu = mtu;
}
#endif /* CONFIG_BT_TESTING && CONFIG_BT_ISO */

int bt_enable(bt_ready_cb_t cb)
{
	int err;

	if (IS_ENABLED(CONFIG_ZTEST) && bt_dev.hci == NULL) {
		LOG_ERR("No DT chosen property for HCI");
		return -ENODEV;
	}

	if (atomic_test_and_set_bit(bt_dev.flags, BT_DEV_ENABLING)) {
		return -EALREADY;
	}

	if (atomic_test_bit(bt_dev.flags, BT_DEV_DISABLING)) {
		err = -EAGAIN;
		goto failed;
	}

	if (!device_is_ready(bt_dev.hci)) {
		LOG_ERR("HCI driver is not ready");
		err = -ENODEV;
		goto failed;
	}

	bt_monitor_new_index(BT_MONITOR_TYPE_PRIMARY, BT_HCI_BUS, BT_ADDR_ANY, BT_HCI_NAME);

	if (atomic_test_bit(bt_dev.flags, BT_DEV_OPEN)) {
		err = -EALREADY;
		goto failed;
	}

	/* Keep the queue alive across enable/disable cycles because delayable
	 * host work may outlive an individual cycle.
	 */
	bt_workq_start();

	if (IS_ENABLED(CONFIG_BT_SETTINGS)) {
		err = bt_settings_init();
		if (err) {
			goto failed;
		}
	} else if (IS_ENABLED(CONFIG_BT_DEVICE_NAME_DYNAMIC)) {
		err = bt_set_name(CONFIG_BT_DEVICE_NAME);
		if (err) {
			LOG_WRN("Failed to set device name (%d)", err);
			/* Not a critical error, so continue with initialization. */
			err = 0;
		}
	}

	ready_cb = cb;

	/* Give cmd_sem allowing to send first HCI_Reset cmd, the only
	 * exception is if the controller requests to wait for an
	 * initial Command Complete for NOP.
	 */
	if (!IS_ENABLED(CONFIG_BT_WAIT_NOP)) {
		k_sem_init(&bt_dev.ncmd_sem, 1, 1);
	} else {
		k_sem_init(&bt_dev.ncmd_sem, 0, 1);
	}
	cmd_allowed = !IS_ENABLED(CONFIG_BT_WAIT_NOP);
	sys_slist_init(&bt_dev.cmd_tx_queue);
	cmd_ops_init();
	atomic_clear_bit(bt_dev.flags, BT_DEV_CMD_FAILED);

	if (IS_ENABLED(CONFIG_BT_HCI_SET_PUBLIC_ADDR)) {
		/* Set on every enable, and cleared when there is no public
		 * identity, so that an address an earlier enable left behind is
		 * not applied to the controller by this one.
		 */
		if (bt_dev.id_count > 0 &&
		    bt_dev.id_addr[BT_ID_DEFAULT].type == BT_ADDR_LE_PUBLIC) {
			bt_hci_set_public_addr(bt_dev.hci, &bt_dev.id_addr[BT_ID_DEFAULT].a);
		} else {
			bt_hci_set_public_addr(bt_dev.hci, BT_ADDR_ANY);
		}
	}

	/* Cleared before the open, as the Controller may send right after it. */
	atomic_clear_bit(bt_dev.flags, BT_DEV_CTLR_RX);

	err = bt_hci_open(bt_dev.hci, bt_recv);
	if (err) {
		LOG_ERR("HCI driver open failed (%d)", err);
		goto failed;
	}

	atomic_set_bit(bt_dev.flags, BT_DEV_OPEN);

	bt_monitor_send(BT_MONITOR_OPEN_INDEX, NULL, 0);

	if (!cb) {
		return bt_init();
	}

	k_work_submit(&bt_dev.init);
	return 0;

failed:
	atomic_clear_bit(bt_dev.flags, BT_DEV_ENABLING);
	return err;
}

int bt_disable(void)
{
	bool was_ready;
	int err;

	if (atomic_test_and_set_bit(bt_dev.flags, BT_DEV_DISABLING)) {
		return -EALREADY;
	}

	if (atomic_test_bit(bt_dev.flags, BT_DEV_ENABLING)) {
		atomic_clear_bit(bt_dev.flags, BT_DEV_DISABLING);
		return -EAGAIN;
	}

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_OPEN)) {
		atomic_clear_bit(bt_dev.flags, BT_DEV_DISABLING);
		return -EALREADY;
	}

	/* A driver without a close() op cannot be disabled. Find that out
	 * before anything is torn down, none of which can be undone.
	 */
	if (!bt_hci_can_close(bt_dev.hci)) {
		atomic_clear_bit(bt_dev.flags, BT_DEV_DISABLING);
		return -ENOSYS;
	}

	/* Clear BT_DEV_READY before disabling HCI link. It is not set if
	 * bt_enable() failed after opening the transport, in which case a
	 * failed disable must not set it either.
	 *
	 * The TX processor holds the host lock for a whole pass, so with the
	 * lock held here no pass is under way in another thread when the
	 * flag changes: what a pass has picked up has been sent, and every
	 * later one holds back what is queued for the connections.
	 */
	bt_dev_lock();
	was_ready = atomic_test_and_clear_bit(bt_dev.flags, BT_DEV_READY);
	bt_dev_unlock();

#if defined(CONFIG_BT_BROADCASTER)
	bt_adv_reset_adv_pool();
#endif /* CONFIG_BT_BROADCASTER */

#if defined(CONFIG_BT_PRIVACY)
	k_work_cancel_delayable(&bt_dev.rpa_update);
#endif /* CONFIG_BT_PRIVACY */

#if defined(CONFIG_BT_PER_ADV_SYNC)
	bt_periodic_sync_disable();
#endif /* CONFIG_BT_PER_ADV_SYNC */

	/* Stop low-priority RX processing before resetting and closing the
	 * transport: new packets are no longer queued (see
	 * rx_teardown_active()), already-queued ones are discarded here, and
	 * an in-flight RX work item is waited for while the transport is
	 * still able to serve any HCI commands it may issue. High-priority
	 * (RECV_PRIO) events are unaffected, as the HCI Reset below relies on
	 * them. The workqueue itself is kept running, since delayable host
	 * work may remain scheduled across an enable/disable cycle.
	 */
	for (struct net_buf *buf = rx_queue_get(); buf != NULL; buf = rx_queue_get()) {
		net_buf_unref(buf);
	}

	bt_dev.rx_discard = 0U;

	if (bt_is_work_thread()) {
		(void)k_work_cancel(&rx_work);
	} else {
		struct k_work_sync sync;

		(void)k_work_cancel_sync(&rx_work, &sync);
	}

	/* Like the RX work item, the work items that complete pairings store
	 * keys, which are reset below.
	 */
	if (IS_ENABLED(CONFIG_BT_SMP)) {
		bt_smp_cancel_sent_work_sync();
	}

#if defined(CONFIG_BT_CONN) && (CONFIG_BT_EXT_ADV_MAX_ADV_SET > 1)
	/* The advertising set terminated events that these wait for are gone */
	(void)memset(bt_dev.cached_conn_complete, 0, sizeof(bt_dev.cached_conn_complete));
#endif

	/* Reset the Controller, unless it has stopped responding to commands.
	 * In that case the reset is left to the next bt_enable().
	 */
	if (!drv_quirk_no_reset() && !atomic_test_bit(bt_dev.flags, BT_DEV_CMD_FAILED)) {

		err = bt_hci_cmd_send_sync(BT_HCI_OP_RESET, NULL, NULL);
		if (err) {
			LOG_ERR("Failed to reset BLE controller");
			if (was_ready) {
				atomic_set_bit(bt_dev.flags, BT_DEV_READY);
				/* Resume sending the data that was held back */
				bt_tx_irq_raise();
			}
			atomic_clear_bit(bt_dev.flags, BT_DEV_DISABLING);
			return err;
		}

		hci_reset_complete();
	}

	/* Tear down the connections only after the controller has been reset:
	 * until then it still owns the packets in flight and reports their
	 * completion, which must find the TX bookkeeping intact. What is left
	 * afterwards is completed by the host with an error. Neither the ISO
	 * nor the connection cleanup sends HCI commands.
	 */
	if (IS_ENABLED(CONFIG_BT_ISO)) {
		bt_iso_reset();
	}

#if defined(CONFIG_BT_CONN)
	if (IS_ENABLED(CONFIG_BT_SMP)) {
		bt_pub_key_hci_disrupted();
	}
	bt_conn_cleanup_all();
#endif /* CONFIG_BT_CONN */

	/* Mark the transport closed before purging the command queue: a
	 * command is refused after this point (see bt_hci_cmd_send()), so
	 * nothing is left behind for the next enable.
	 *
	 * The TX processor holds the host lock from taking a command off the
	 * queue until the driver's send() has returned. It also holds it while
	 * it encodes an operation, which is then in no queue where the purge
	 * could find it. With the lock held here, the TX processor is neither
	 * sending a command nor encoding an operation when the transport is
	 * closed, and the next time it runs it finds the transport closed.
	 * Without the lock, a command could reach the driver while the
	 * transport is being closed, or after the next bt_enable() has opened
	 * it again.
	 */
	bt_dev_lock();
	atomic_clear_bit(bt_dev.flags, BT_DEV_OPEN);
	hci_cmd_queue_purge(-EHOSTDOWN);
	bt_dev_unlock();

	err = bt_hci_close(bt_dev.hci);
	if (err) {
		/* The transport is still open, but what has been torn down
		 * cannot be brought back: the connections are gone, and the
		 * controller has been reset unless the driver has the
		 * no-reset quirk. So the stack is left not ready, where all
		 * that can be done is to try the disable again.
		 */
		atomic_set_bit(bt_dev.flags, BT_DEV_OPEN);
		atomic_clear_bit(bt_dev.flags, BT_DEV_DISABLING);
		return err;
	}

	hci_cmd_sent_purge();

#if defined(CONFIG_BT_CONN)
	/* A controller that has not been reset can report a disconnection
	 * until the transport is closed. A connection after the next
	 * bt_enable() would take its record.
	 */
	disconnected_handles_reset();
#endif /* CONFIG_BT_CONN */

	/* Some functions rely on checking this bitfield */
	ARRAY_FOR_EACH(bt_dev.supported_commands, i) {
		atomic_clear(&bt_dev.supported_commands[i]);
	}

	if (IS_ENABLED(CONFIG_BT_SETTINGS)) {
		bt_settings_flush();
	}

	/* Reset IDs and corresponding keys. */
	bt_dev.id_count = 0;
#if defined(CONFIG_BT_SETTINGS) && defined(CONFIG_BT_PRIVACY)
	(void)memset(bt_dev.irk, 0, sizeof(bt_dev.irk));
#endif
#if defined(CONFIG_BT_SMP)
	bt_dev.le.rl_entries = 0;
	bt_keys_reset();
#endif

	/* If random address was set up - clear it */
	bt_addr_copy(&bt_dev.random_addr, BT_ADDR_ANY);

	bt_monitor_send(BT_MONITOR_CLOSE_INDEX, NULL, 0);

	atomic_clear_bit(bt_dev.flags, BT_DEV_DISABLING);

	return 0;
}

bool bt_is_ready(void)
{
	return atomic_test_bit(bt_dev.flags, BT_DEV_READY);
}

#define DEVICE_NAME_LEN (sizeof(CONFIG_BT_DEVICE_NAME) - 1)
#if defined(CONFIG_BT_DEVICE_NAME_DYNAMIC)
BUILD_ASSERT(DEVICE_NAME_LEN < CONFIG_BT_DEVICE_NAME_MAX);
#else
BUILD_ASSERT(DEVICE_NAME_LEN < 248);
#endif

int bt_set_name(const char *name)
{
#if defined(CONFIG_BT_DEVICE_NAME_DYNAMIC)
	size_t len = strlen(name);
	int err;

	if (len > CONFIG_BT_DEVICE_NAME_MAX) {
		return -ENOMEM;
	}

	if (!strcmp(bt_dev.name, name)) {
		return 0;
	}

	if (IS_ENABLED(CONFIG_BT_CLASSIC) && BT_FEAT_BREDR(bt_dev.features) &&
	    atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		err = bt_br_write_local_name(name);
		if (err != 0) {
			LOG_ERR("Unable to set local name %d", err);
			return err;
		}
	}

	memcpy(bt_dev.name, name, len);
	bt_dev.name[len] = '\0';

	if (IS_ENABLED(CONFIG_BT_SETTINGS)) {
		err = bt_settings_store_name(bt_dev.name, len);
		if (err) {
			LOG_WRN("Unable to store name");
		}
	}

	return 0;
#else
	return -ENOMEM;
#endif
}

const char *bt_get_name(void)
{
#if defined(CONFIG_BT_DEVICE_NAME_DYNAMIC)
	return bt_dev.name;
#else
	return CONFIG_BT_DEVICE_NAME;
#endif
}

uint16_t bt_get_appearance(void)
{
#if defined(CONFIG_BT_DEVICE_APPEARANCE_DYNAMIC)
	return bt_dev.appearance;
#else
	return CONFIG_BT_DEVICE_APPEARANCE;
#endif
}

#if defined(CONFIG_BT_DEVICE_APPEARANCE_DYNAMIC)
int bt_set_appearance(uint16_t appearance)
{
	if (bt_dev.appearance != appearance) {
		if (IS_ENABLED(CONFIG_BT_SETTINGS)) {
			int err = bt_settings_store_appearance(&appearance, sizeof(appearance));
			if (err) {
				LOG_ERR("Unable to save setting 'bt/appearance' (err %d).", err);
				return err;
			}
		}

		bt_dev.appearance = appearance;
	}

	return 0;
}
#endif

int bt_le_get_local_features(struct bt_le_local_features *remote_info)
{
	if (remote_info == NULL) {
		return -EINVAL;
	}

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	memcpy(remote_info->features, bt_dev.le.features, sizeof(remote_info->features));
	remote_info->states = bt_dev.le.states;
	remote_info->acl_mtu = COND_CODE_1(CONFIG_BT_CONN, (bt_dev.le.acl_mtu), (0));
	remote_info->acl_pkts = COND_CODE_1(CONFIG_BT_CONN, (bt_dev.le.acl_pkts.limit), (0));
	if (IS_ENABLED(CONFIG_BT_CLASSIC) && remote_info->acl_mtu == 0U) {
		/* Without LE buffers the semaphore keeps the limit of a previous Controller */
		remote_info->acl_pkts = 0U;
	}
	remote_info->iso_mtu = COND_CODE_1(CONFIG_BT_ISO, (bt_dev.le.iso_mtu), (0));
	remote_info->iso_pkts = COND_CODE_1(CONFIG_BT_ISO, (bt_dev.le.iso_limit), (0));
	remote_info->rl_size = COND_CODE_1(CONFIG_BT_SMP, (bt_dev.le.rl_size), (0));
	remote_info->max_adv_data_len =
		COND_CODE_1(CONFIG_BT_BROADCASTER, (bt_dev.le.max_adv_data_len), (0));

	return 0;
}

bool bt_le_bond_exists(uint8_t id, const bt_addr_le_t *addr)
{
	if (IS_ENABLED(CONFIG_BT_SMP)) {
		struct bt_keys *keys = bt_keys_find_addr(id, addr);

		/* if there are any keys stored then device is bonded */
		return keys && keys->keys;
	} else {
		return false;
	}
}

#if defined(CONFIG_BT_FILTER_ACCEPT_LIST)
int bt_le_filter_accept_list_add(const bt_addr_le_t *addr)
{
	struct bt_hci_cp_le_add_dev_to_fal *cp;
	struct net_buf *buf;
	int err;

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	if (!bt_dev_le_supported()) {
		return -ENOTSUP;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	bt_addr_le_copy(&cp->addr, addr);

	err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_ADD_DEV_TO_FAL, net_buf_take_plain(&buf), NULL);
	if (err) {
		LOG_ERR("Failed to add device to filter accept list");

		return err;
	}

	return 0;
}

int bt_le_filter_accept_list_remove(const bt_addr_le_t *addr)
{
	struct bt_hci_cp_le_rem_dev_from_fal *cp;
	struct net_buf *buf;
	int err;

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	if (!bt_dev_le_supported()) {
		return -ENOTSUP;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	bt_addr_le_copy(&cp->addr, addr);

	err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_REM_DEV_FROM_FAL, net_buf_take_plain(&buf), NULL);
	if (err) {
		LOG_ERR("Failed to remove device from filter accept list");
		return err;
	}

	return 0;
}

int bt_le_filter_accept_list_clear(void)
{
	int err;

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	if (!bt_dev_le_supported()) {
		return -ENOTSUP;
	}

	err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_CLEAR_FAL, NULL, NULL);
	if (err) {
		LOG_ERR("Failed to clear filter accept list");
		return err;
	}

	return 0;
}
#endif /* defined(CONFIG_BT_FILTER_ACCEPT_LIST) */

int bt_le_set_chan_map(uint8_t chan_map[5])
{
	struct bt_hci_cp_le_set_host_chan_classif *cp;
	struct net_buf *buf;

	if (!(IS_ENABLED(CONFIG_BT_CENTRAL) || IS_ENABLED(CONFIG_BT_BROADCASTER))) {
		return -ENOTSUP;
	}

	if (!bt_dev_cmd_supported(BT_DEV_CMD_LE_SET_HOST_CHAN_CLASSIF)) {
		LOG_WRN("Set Host Channel Classification command is "
			"not supported");
		return -ENOTSUP;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));

	memcpy(&cp->ch_map[0], &chan_map[0], 4);
	cp->ch_map[4] = chan_map[4] & BIT_MASK(5);

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_HOST_CHAN_CLASSIF,
				    net_buf_take_plain(&buf), NULL);
}

#if defined(CONFIG_BT_RPA_TIMEOUT_DYNAMIC)
int bt_le_set_rpa_timeout(uint16_t new_rpa_timeout)
{
	if ((new_rpa_timeout == 0) || (new_rpa_timeout > 3600)) {
		return -EINVAL;
	}

	if (new_rpa_timeout == bt_dev.rpa_timeout) {
		return 0;
	}

	bt_dev.rpa_timeout = new_rpa_timeout;
	atomic_set_bit(bt_dev.flags, BT_DEV_RPA_TIMEOUT_CHANGED);

	return 0;
}
#endif

int bt_configure_data_path(uint8_t dir, uint8_t id, uint8_t vs_config_len,
			   const uint8_t *vs_config)
{
	struct bt_hci_rp_configure_data_path *rp;
	struct bt_hci_cp_configure_data_path *cp;
	struct net_buf *rsp;
	struct net_buf *buf;
	int err;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->data_path_dir = dir;
	cp->data_path_id  = id;
	cp->vs_config_len = vs_config_len;
	if (vs_config_len) {
		(void)memcpy(cp->vs_config, vs_config, vs_config_len);
	}

	err = bt_hci_cmd_send_sync(BT_HCI_OP_CONFIGURE_DATA_PATH, net_buf_take_plain(&buf), &rsp);
	if (err) {
		return err;
	}

	rp = (void *)rsp->data;
	if (rp->status) {
		err = -EIO;
	}
	net_buf_unref(rsp);

	return err;
}

/* Return `true` if a command was processed/sent */
static bool process_pending_cmd(k_timeout_t timeout)
{
	if (!cmd_admission_open()) {
		hci_cmd_queue_purge(-EHOSTDOWN);
		return false;
	}

	if (!sys_slist_is_empty(&bt_dev.cmd_tx_queue)) {
		if (ctlr_sem_take(&bt_dev.ncmd_sem, timeout) == 0) {
			return hci_core_send_cmd();
		}
	}

	return false;
}

static void tx_processor(struct k_work *item)
{
	LOG_DBG("TX process start");

	/* The whole TX processing pass (command and data processors) runs
	 * under the host lock, which replaces the historical reliance on
	 * cooperative scheduling (k_sched_lock). This serializes it against
	 * bt_conn_data_ready()/l2cap raise/cancel_data_ready() and the other
	 * host-lock sections.
	 *
	 * Ordering rule: no code may wait, while holding the host lock,
	 * on anything produced by the HCI prio path (ncmd_sem, command
	 * completion). All resource acquisitions on this path are K_NO_WAIT.
	 * Note that the HCI driver's send() is called with the lock held;
	 * drivers that deliver events synchronously from send() (e.g. the
	 * native controller) re-enter bt_recv() on this thread, which is
	 * fine since the lock is recursive.
	 */
	bt_dev_lock();

	/* The operations get their buffers with the host lock held, which
	 * their encoders rely on. This happens here and in
	 * bt_hci_cmd_op_wait(), but not in a synchronous sender that drains
	 * the command queue from the system workqueue, as that sender does
	 * not hold the lock.
	 */
	cmd_ops_dispatch();

	if (process_pending_cmd(K_NO_WAIT)) {
		/* If we processed a command, let the scheduler run before
		 * processing another command (or data).
		 */
		bt_tx_irq_raise();
		goto exit;
	}

	/* Hand over control to conn to process pending data */
	if (IS_ENABLED(CONFIG_BT_CONN_TX)) {
		bt_conn_tx_processor();
	}

exit:
	bt_dev_unlock();
}

/**
 * This work item shall never be cancelled.
 */
static K_WORK_DEFINE(tx_work, tx_processor);

#if defined(CONFIG_BT_TX_PROCESSOR_THREAD)
static K_KERNEL_STACK_DEFINE(bt_tx_processor_stack, CONFIG_BT_TX_PROCESSOR_STACK_SIZE);

/**
 * This work queue shall never be stopped, drained or plugged.
 */
static struct k_work_q bt_tx_processor_workq;

static int bt_tx_processor_init(void)
{
	struct k_work_queue_config cfg = {};

	if (IS_ENABLED(CONFIG_THREAD_NAME)) {
		cfg.name = "bt_tx_processor";
	}

	k_work_queue_start(&bt_tx_processor_workq, bt_tx_processor_stack,
			   K_KERNEL_STACK_SIZEOF(bt_tx_processor_stack),
			   CONFIG_BT_TX_PROCESSOR_THREAD_PRIO, &cfg);

	return 0;
}

/* Priority 999 is the last to run in POST_KERNEL. We don't actually
 * care when it runs, so long as it's before APPLICATION, when
 * `bt_enable()` can be called. Running it last will allow more urgent
 * initializations competing for CPU time to complete first.
 */
SYS_INIT(bt_tx_processor_init, POST_KERNEL, 999);
#endif /* CONFIG_BT_TX_PROCESSOR_THREAD */

/**
 * This function shall not be called before init level APPLICATION.
 */
void bt_tx_irq_raise(void)
{
	int __maybe_unused err;
	LOG_DBG("kick TX");
#if defined(CONFIG_BT_TX_PROCESSOR_THREAD)
	err = k_work_submit_to_queue(&bt_tx_processor_workq, &tx_work);
	__ASSERT(err >= 0, "%d", err);
	/* Assertions:
	 *
	 * EBUSY shall not occur because `bt_tx_processor_workq` shall
	 * never be draining or plugged, and `tx_work` shall never be
	 * cancelled.
	 *
	 * EINVAL is not possible because taking address of variable
	 * cannot result in the null pointer.
	 *
	 * ENODEV shall not occur because `bt_tx_processor_workq` shall
	 * never be stopped, is started before init level APPLICATION,
	 * and this function shall not be called before init level
	 * APPLICATION.
	 *
	 * The above is an exhaustive list of the API errors.
	 *
	 * Defensive coding: If any error occurs and asserts are
	 * disabled, the program will recover if bt_tx_irq_raise is
	 * called again and is successful. No cleanup is needed.
	 */
#else
	k_work_submit(&tx_work);
#endif
}
