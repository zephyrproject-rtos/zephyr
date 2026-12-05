/*
 * Copyright (c) 2026 Meta Platforms, Inc.
 * SPDX-License-Identifier: Apache-2.0
 *
 * The USB-C Protocol Layer's Extended Message handling: usbc_prl.c runs
 * against a fake TCPC and a stubbed Policy Engine, and each test plays a
 * sequence of transmissions, acknowledgments and received messages through
 * prl_run(). The Device Policy Manager's side is prl_send_ext_data_msg() and
 * the EXT_MSG_SENT and EXT_MSG_NOT_SENT notifications.
 */

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>
#include <zephyr/drivers/usb_c/usbc_tcpc.h>

#include "usbc_stack.h"

LOG_MODULE_REGISTER(usbc_stack, CONFIG_USBC_STACK_LOG_LEVEL);

/* ---- Policy Engine and Type-C stubs ------------------------------------ */

static struct {
	int msg_received;
	int msg_sent;
	int report_error;
	int report_discard;
	enum pe_error last_error;
	enum pd_packet_type last_error_type;
	int ext_sent;
	int ext_not_sent;
	/* Send again from the EXT_MSG_NOT_SENT callback, recording the result */
	bool retry_on_not_sent;
	int retry_ret;
	/*
	 * Send as another thread would, once the Tx handler has released a
	 * message but before its outcome is reported
	 */
	bool send_before_outcome;
	int before_ret;
	int outcomes_before;
	uint32_t last_rx_len;
	uint8_t last_rx_type;
	bool last_rx_extended;
} pe;

void pe_message_received(const struct device *dev)
{
	struct usbc_port_data *data = dev->data;

	pe.msg_received++;
	pe.last_rx_len = data->prl_rx->emsg.len;
	pe.last_rx_type = data->prl_rx->emsg.header.message_type;
	pe.last_rx_extended = data->prl_rx->emsg.header.extended;
}

void pe_message_sent(const struct device *dev)
{
	ARG_UNUSED(dev);

	pe.msg_sent++;
}

void pe_report_error(const struct device *dev, const enum pe_error e,
		     const enum pd_packet_type type)
{
	ARG_UNUSED(dev);

	pe.report_error++;
	pe.last_error = e;
	pe.last_error_type = type;
}

static uint8_t retry_payload[10];

void policy_notify(const struct device *dev, const enum usbc_policy_notify_t notify)
{
	if ((notify == EXT_MSG_SENT || notify == EXT_MSG_NOT_SENT) && pe.send_before_outcome) {
		pe.send_before_outcome = false;
		pe.outcomes_before = pe.ext_sent + pe.ext_not_sent;
		pe.before_ret = prl_send_ext_data_msg(dev, PD_PACKET_SOP, PD_EXT_MANUFACTURER_INFO,
						      retry_payload, sizeof(retry_payload));
	}

	if (notify == EXT_MSG_SENT) {
		pe.ext_sent++;
	} else if (notify == EXT_MSG_NOT_SENT) {
		pe.ext_not_sent++;
		if (pe.retry_on_not_sent) {
			pe.retry_on_not_sent = false;
			pe.retry_ret =
				prl_send_ext_data_msg(dev, PD_PACKET_SOP, PD_EXT_MANUFACTURER_INFO,
						      retry_payload, sizeof(retry_payload));
		}
	}
}

void pe_report_discard(const struct device *dev)
{
	ARG_UNUSED(dev);

	pe.report_discard++;
}

enum tc_power_role pe_get_power_role(const struct device *dev)
{
	ARG_UNUSED(dev);

	return TC_ROLE_SINK;
}

enum tc_data_role pe_get_data_role(const struct device *dev)
{
	ARG_UNUSED(dev);

	return TC_ROLE_UFP;
}

enum tc_cable_plug pe_get_cable_plug(const struct device *dev)
{
	ARG_UNUSED(dev);

	return PD_PLUG_FROM_DFP_UFP;
}

bool pe_dpm_initiated_ams(const struct device *dev)
{
	ARG_UNUSED(dev);

	return false;
}

void pe_first_msg_sent(const struct device *dev)
{
	ARG_UNUSED(dev);
}

void pe_hard_reset_sent(const struct device *dev)
{
	ARG_UNUSED(dev);
}

void pe_got_soft_reset(const struct device *dev)
{
	ARG_UNUSED(dev);
}

void pe_got_hard_reset(const struct device *dev)
{
	ARG_UNUSED(dev);
}

void tc_select_src_collision_rp(const struct device *dev, enum tc_rp_value rp)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(rp);
}

bool tc_is_in_attached_state(const struct device *dev)
{
	ARG_UNUSED(dev);

	return true;
}

void usbc_bypass_next_sleep(const struct device *dev)
{
	ARG_UNUSED(dev);
}

/* ---- Fake TCPC --------------------------------------------------------- */

#define MAX_MSGS 32

static struct {
	tcpc_alert_handler_cb_t cb;
	void *cb_data;
	struct pd_msg tx[MAX_MSGS];
	int tx_count;
	struct pd_msg rx[MAX_MSGS];
	int rx_head;
	int rx_tail;
} tcpc;

static int fake_transmit_data(const struct device *dev, struct pd_msg *msg)
{
	ARG_UNUSED(dev);

	zassert_true(tcpc.tx_count < MAX_MSGS);
	tcpc.tx[tcpc.tx_count++] = *msg;
	return 0;
}

static int fake_get_rx_pending_msg(const struct device *dev, struct pd_msg *buf)
{
	ARG_UNUSED(dev);

	if (tcpc.rx_head == tcpc.rx_tail) {
		return 0;
	}
	*buf = tcpc.rx[tcpc.rx_head++];
	return 1;
}

static int fake_set_alert_handler_cb(const struct device *dev, tcpc_alert_handler_cb_t handler,
				     void *data)
{
	ARG_UNUSED(dev);

	tcpc.cb = handler;
	tcpc.cb_data = data;
	return 0;
}

static int fake_set_rx_enable(const struct device *dev, bool enable)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(enable);

	return 0;
}

static int fake_set_pd_rev(const struct device *dev, enum pd_rev_type rev)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(rev);

	return 0;
}

static DEVICE_API(tcpc, fake_api) = {
	.transmit_data = fake_transmit_data,
	.get_rx_pending_msg = fake_get_rx_pending_msg,
	.set_alert_handler_cb = fake_set_alert_handler_cb,
	.set_rx_enable = fake_set_rx_enable,
	.set_pd_rev = fake_set_pd_rev,
};

static struct device_state tcpc_state = {.initialized = true};
static const struct device fake_tcpc = {
	.name = "fake_tcpc",
	.api = &fake_api,
	.state = &tcpc_state,
};

/* ---- The port ---------------------------------------------------------- */

static struct protocol_layer_rx_t prl_rx;
static struct protocol_layer_tx_t prl_tx;
static struct protocol_hard_reset_t prl_hr;
static struct protocol_layer_rch_t prl_rch;
static struct protocol_layer_tch_t prl_tch;
static struct usbc_port_data port;
static struct device_state port_state = {.initialized = true};
static const struct device port_dev = {
	.name = "port",
	.data = &port,
	.state = &port_state,
};

static int partner_msg_id;
static int cable_msg_id;

/*
 * Interleaving hooks. When armed, a wrapped call stands in for a point where
 * the Protocol Layer is preempted by another thread, which then calls
 * prl_send_ext_data_msg(), or whatever action says. Only where interrupts
 * are enabled: inside a locked region no other thread could run, so the hook
 * stands down.
 */
static struct {
	bool armed;
	/* memcpy() from this buffer, or usbc_timer_stop() if NULL */
	const void *src;
	/* Matching calls to let pass first */
	int skip;
	/* What the other thread does; NULL to send */
	void (*action)(void);
	bool fired;
	int suppressed;
	int ret;
} hook;

static bool irqs_unlocked(void)
{
	unsigned int key = irq_lock();
	bool unlocked = arch_irq_unlocked(key);

	irq_unlock(key);
	return unlocked;
}

static void hook_maybe_run(void)
{
	if (hook.skip > 0) {
		hook.skip--;
		return;
	}
	if (!irqs_unlocked()) {
		hook.suppressed++;
		return;
	}
	hook.armed = false;
	hook.fired = true;
	if (hook.action != NULL) {
		hook.action();
		return;
	}
	hook.ret = prl_send_ext_data_msg(&port_dev, PD_PACKET_SOP, PD_EXT_MANUFACTURER_INFO,
					 retry_payload, sizeof(retry_payload));
}

void *__real_memcpy(void *dst, const void *src, size_t n);
void *__wrap_memcpy(void *dst, const void *src, size_t n)
{
	if (hook.armed && hook.src != NULL && src == hook.src) {
		hook_maybe_run();
	}
	return __real_memcpy(dst, src, n);
}

void __real_usbc_timer_stop(struct usbc_timer_t *usbc_timer);
void __wrap_usbc_timer_stop(struct usbc_timer_t *usbc_timer)
{
	if (hook.armed && hook.src == NULL) {
		hook_maybe_run();
	}
	__real_usbc_timer_stop(usbc_timer);
}

static void run(int cycles)
{
	for (int i = 0; i < cycles; i++) {
		prl_run(&port_dev);
	}
}

static void alert(enum tcpc_alert a)
{
	tcpc.cb(&fake_tcpc, tcpc.cb_data, a);
}

/* GoodCRC for the message in flight */
static void ack(void)
{
	alert(TCPC_ALERT_TRANSMIT_MSG_SUCCESS);
	run(3);
}

/* Hand the TCPC a message from the partner, without running the stack */
static void partner_queue(struct pd_msg *msg)
{
	msg->type = PD_PACKET_SOP;
	msg->header.message_id = partner_msg_id++ & 7;
	msg->header.specification_revision = PD_REV30;
	msg->header.port_power_role = TC_ROLE_SOURCE;
	msg->header.port_data_role = TC_ROLE_DFP;
	tcpc.rx[tcpc.rx_tail++] = *msg;
	alert(TCPC_ALERT_MSG_STATUS);
}

static void partner_send(struct pd_msg *msg)
{
	partner_queue(msg);
	run(3);
}

/* A message from the cable plug, on SOP' */
static void cable_send(struct pd_msg *msg)
{
	msg->type = PD_PACKET_SOP_PRIME;
	msg->header.message_id = cable_msg_id++ & 7;
	msg->header.specification_revision = PD_REV30;
	msg->header.port_power_role = PD_PLUG_FROM_CABLE_VPD;
	tcpc.rx[tcpc.rx_tail++] = *msg;
	alert(TCPC_ALERT_MSG_STATUS);
	run(3);
}

static void partner_ctrl(enum pd_ctrl_msg_type type)
{
	struct pd_msg msg = {0};

	msg.header.message_type = type;
	partner_send(&msg);
}

static void make_chunk_request(struct pd_msg *msg, uint8_t ext_type, int chunk_number)
{
	union pd_ext_header ext = {.chunked = 1, .request_chunk = 1, .chunk_number = chunk_number};

	*msg = (struct pd_msg){0};
	msg->header.message_type = ext_type;
	msg->header.extended = 1;
	msg->header.number_of_data_objects = 1;
	sys_put_le16(ext.raw_value, msg->data);
	msg->len = 4;
}

static void partner_chunk_request(uint8_t ext_type, int chunk_number)
{
	struct pd_msg msg;

	make_chunk_request(&msg, ext_type, chunk_number);
	partner_send(&msg);
}

static void partner_chunk(uint8_t ext_type, int chunk_number, uint16_t data_size)
{
	struct pd_msg msg = {0};
	union pd_ext_header ext = {
		.chunked = 1, .chunk_number = chunk_number, .data_size = data_size};
	uint32_t off = chunk_number * PD_MAX_EXTENDED_MSG_CHUNK_LEN;
	uint32_t n = MIN(data_size - off, PD_MAX_EXTENDED_MSG_CHUNK_LEN);

	msg.header.message_type = ext_type;
	msg.header.extended = 1;
	msg.header.number_of_data_objects = DIV_ROUND_UP(2 + n, 4);
	sys_put_le16(ext.raw_value, msg.data);
	for (uint32_t i = 0; i < n; i++) {
		msg.data[2 + i] = (uint8_t)(off + i);
	}
	msg.len = 2 + n;
	partner_send(&msg);
}

/* What the Policy Engine does to send Sink_Capabilities: emsg directly. */
static void pe_queue_sink_cap(void)
{
	sys_put_le32(0x0001912c, prl_tx.emsg.data);
	prl_tx.emsg.len = 4;
	prl_send_data_msg(&port_dev, PD_PACKET_SOP, PD_DATA_SINK_CAP);
	run(3);
}

static uint8_t payload[60];

static void dpm_send_ext_len(uint32_t len)
{
	for (int i = 0; i < sizeof(payload); i++) {
		payload[i] = 0xa0 + i;
	}
	zassert_ok(prl_send_ext_data_msg(&port_dev, PD_PACKET_SOP, PD_EXT_MANUFACTURER_INFO,
					 payload, len));
	run(3);
}

static void dpm_send_ext(void)
{
	dpm_send_ext_len(sizeof(payload));
}

/* Assertions on transmitted message n */
static void expect_chunk(int n, int chunk_number)
{
	struct pd_msg *m = &tcpc.tx[n];
	union pd_ext_header ext;

	zassert_true(n < tcpc.tx_count, "message %d was never sent", n);
	zassert_true(m->header.extended, "message %d not extended", n);
	zassert_equal(m->header.message_type, PD_EXT_MANUFACTURER_INFO);
	ext.raw_value = sys_get_le16(m->data);
	zassert_false(ext.request_chunk);
	zassert_equal(ext.chunk_number, chunk_number, "message %d is chunk %d, not %d", n,
		      ext.chunk_number, chunk_number);
	zassert_equal(m->len % 4, 0, "padding not counted");
	zassert_equal(m->header.number_of_data_objects * 4, m->len);
}

static void expect_chunk_request(int n, int chunk_number)
{
	struct pd_msg *m = &tcpc.tx[n];
	union pd_ext_header ext;

	zassert_true(n < tcpc.tx_count, "message %d was never sent", n);
	zassert_true(m->header.extended);
	ext.raw_value = sys_get_le16(m->data);
	zassert_true(ext.request_chunk, "message %d is not a Chunk Request", n);
	zassert_equal(ext.chunk_number, chunk_number);
	zassert_equal(m->len, 4, "Chunk Request not padded to one data object");
}

static void expect_sink_cap(int n)
{
	struct pd_msg *m = &tcpc.tx[n];

	zassert_true(n < tcpc.tx_count, "message %d (Sink_Capabilities) was never sent", n);
	zassert_false(m->header.extended, "Sink_Capabilities sent as an Extended Message");
	zassert_equal(m->header.message_type, PD_DATA_SINK_CAP, "message %d is type %d", n,
		      m->header.message_type);
	zassert_equal(m->header.number_of_data_objects, 1);
	zassert_equal(sys_get_le32(m->data), 0x0001912c);
}

/*
 * Acknowledge everything transmitted, and play the receiver for chunked
 * messages, until nothing more is sent.
 */
static void drive_to_completion(void)
{
	int handled = 0;

	for (int i = 0; i < 40; i++) {
		run(3);
		if (tcpc.tx_count == handled) {
			continue;
		}

		struct pd_msg *m = &tcpc.tx[tcpc.tx_count - 1];
		union pd_ext_header ext = {.raw_value = sys_get_le16(m->data)};

		handled = tcpc.tx_count;
		ack();
		if (m->header.extended && !ext.request_chunk &&
		    (ext.chunk_number + 1) * PD_MAX_EXTENDED_MSG_CHUNK_LEN < ext.data_size) {
			partner_chunk_request(m->header.message_type, ext.chunk_number + 1);
		}
	}
}

static void before(void *f)
{
	ARG_UNUSED(f);

	memset(&pe, 0, sizeof(pe));
	memset(&hook, 0, sizeof(hook));
	memset(&tcpc, 0, sizeof(tcpc));
	memset(&prl_rx, 0, sizeof(prl_rx));
	memset(&prl_tx, 0, sizeof(prl_tx));
	memset(&prl_hr, 0, sizeof(prl_hr));
	memset(&prl_rch, 0, sizeof(prl_rch));
	memset(&prl_tch, 0, sizeof(prl_tch));
	memset(&port, 0, sizeof(port));
	port.prl_rx = &prl_rx;
	port.prl_tx = &prl_tx;
	port.prl_hr = &prl_hr;
	port.prl_rch = &prl_rch;
	port.prl_tch = &prl_tch;
	port.tcpc = &fake_tcpc;
	port.port_thread = k_current_get();
	partner_msg_id = 0;
	cable_msg_id = 0;

	prl_subsys_init(&port_dev);
	prl_start(&port_dev);
	run(3);
	zassert_not_null(tcpc.cb);
}

/* Baseline: a three chunk message, nothing else going on. */
ZTEST(prl_chunking, test_ext_message_alone)
{
	dpm_send_ext();
	expect_chunk(0, 0);
	ack();
	partner_chunk_request(PD_EXT_MANUFACTURER_INFO, 1);
	expect_chunk(1, 1);
	ack();
	partner_chunk_request(PD_EXT_MANUFACTURER_INFO, 2);
	expect_chunk(2, 2);
	ack();

	zassert_equal(tcpc.tx_count, 3);
	zassert_equal(pe.msg_sent, 0, "DPM's message reported to the Policy Engine");
	zassert_equal(pe.ext_sent, 1, "DPM told %d times", pe.ext_sent);
	zassert_equal(pe.report_error, 0);
}

/*
 * The Policy Engine, still in Ready, queues
 * Sink_Capabilities while a chunk is in flight. It must go out after the
 * chunk, and the transfer must carry on.
 */
ZTEST(prl_chunking, test_pe_message_queued_behind_chunk)
{
	dpm_send_ext();
	expect_chunk(0, 0);

	pe_queue_sink_cap();
	zassert_equal(tcpc.tx_count, 1, "sent over the chunk in flight");

	ack();
	expect_sink_cap(1);
	ack();
	zassert_equal(pe.msg_sent, 1, "Sink_Capabilities not reported sent");

	partner_chunk_request(PD_EXT_MANUFACTURER_INFO, 1);
	expect_chunk(2, 1);
	ack();
	partner_chunk_request(PD_EXT_MANUFACTURER_INFO, 2);
	expect_chunk(3, 2);
	ack();

	zassert_equal(pe.msg_sent, 1, "only Sink_Capabilities is the Policy Engine's");
	zassert_equal(pe.ext_sent, 1);
	zassert_equal(pe.report_error, 0);
	zassert_equal(pe.report_discard, 0);
}

/*
 * The Policy Engine queues Sink_Capabilities behind the final chunk. The
 * chunk's acknowledgment completes the DPM's message; it must not complete
 * Sink_Capabilities, which has not been sent yet.
 */
ZTEST(prl_chunking, test_pe_message_behind_final_chunk)
{
	dpm_send_ext();
	ack();
	partner_chunk_request(PD_EXT_MANUFACTURER_INFO, 1);
	ack();
	partner_chunk_request(PD_EXT_MANUFACTURER_INFO, 2);
	expect_chunk(2, 2);

	pe_queue_sink_cap();
	ack();
	zassert_equal(pe.msg_sent, 0, "Sink_Capabilities completed before it was acknowledged");
	zassert_equal(pe.ext_sent, 1);

	expect_sink_cap(3);
	zassert_equal(pe.msg_sent, 0, "Sink_Capabilities completed before its GoodCRC");
	ack();
	zassert_equal(pe.msg_sent, 1);
}

/* A chunk that fails is the DPM's failure, not the Policy Engine's. */
ZTEST(prl_chunking, test_chunk_failure_not_reported_to_pe)
{
	dpm_send_ext();
	expect_chunk(0, 0);
	pe_queue_sink_cap();

	alert(TCPC_ALERT_TRANSMIT_MSG_FAILED);
	run(3);
	zassert_equal(pe.report_error, 0, "chunk failure reported to the Policy Engine");
	zassert_equal(pe.ext_not_sent, 1);

	expect_sink_cap(1);
	ack();
	zassert_equal(pe.msg_sent, 1);
	zassert_equal(pe.report_error, 0);
}

/* A reassembly failure is a Protocol Error, not a transmit error. */
ZTEST(prl_chunking, test_rch_failure_is_protocol_error)
{
	partner_chunk(PD_EXT_MANUFACTURER_INFO, 0, 60);
	expect_chunk_request(0, 1);
	ack();

	k_msleep(PD_T_CHUNK_SENDER_RESPONSE_MAX_MS + 10);
	run(3);
	zassert_equal(pe.report_error, 1);
	zassert_equal(pe.last_error, ERR_CHUNKING, "reported as error %d", pe.last_error);
}

/*
 * The partner interrupts the transfer with Get_Sink_Cap. The Policy Engine
 * answers; the transfer is abandoned without an error or a timeout.
 */
ZTEST(prl_chunking, test_get_sink_cap_interrupts_transfer)
{
	dpm_send_ext();
	expect_chunk(0, 0);
	ack();

	partner_ctrl(PD_CTRL_GET_SINK_CAP);
	zassert_equal(pe.msg_received, 1);
	zassert_equal(pe.last_rx_type, PD_CTRL_GET_SINK_CAP);

	pe_queue_sink_cap();
	expect_sink_cap(1);
	ack();
	zassert_equal(pe.msg_sent, 1);

	/* Past tChunkSenderRequest: no error, nothing more sent */
	k_msleep(PD_T_CHUNK_SENDER_REQUEST_MAX_MS + 10);
	run(5);
	zassert_equal(tcpc.tx_count, 2);
	zassert_equal(pe.report_error, 0, "abandoned transfer reported as an error");
	zassert_equal(pe.ext_not_sent, 1, "DPM not told its message was not sent");
	zassert_equal(pe.ext_sent, 0);

	/* And the handler is free for the next message */
	dpm_send_ext();
	expect_chunk(2, 0);
}

/* A chunk staged while a Policy Engine message is in flight waits for it. */
ZTEST(prl_chunking, test_chunk_waits_behind_pe_message)
{
	pe_queue_sink_cap();
	expect_sink_cap(0);

	dpm_send_ext();
	zassert_equal(tcpc.tx_count, 1, "chunk sent over the message in flight");

	ack();
	zassert_equal(pe.msg_sent, 1);
	expect_chunk(1, 0);
}

/*
 * A message arrives while a Policy Engine message waits behind a chunk: the
 * waiting message is discarded and the Policy Engine told, and it is not
 * sent later.
 */
ZTEST(prl_chunking, test_waiting_pe_message_discarded_by_rx)
{
	dpm_send_ext();
	expect_chunk(0, 0);
	pe_queue_sink_cap();

	partner_ctrl(PD_CTRL_GET_SOURCE_CAP);
	zassert_equal(pe.report_discard, 1, "waiting message not reported discarded");

	ack();
	run(5);
	zassert_equal(tcpc.tx_count, 1, "discarded message sent anyway");
	zassert_equal(pe.msg_sent, 0);
}

/* Receiving: the Policy Engine queues a message while a Chunk Request is in flight. */
ZTEST(prl_chunking, test_pe_message_queued_behind_chunk_request)
{
	partner_chunk(PD_EXT_MANUFACTURER_INFO, 0, 60);
	expect_chunk_request(0, 1);

	pe_queue_sink_cap();
	zassert_equal(tcpc.tx_count, 1);

	ack();
	expect_sink_cap(1);
	ack();
	zassert_equal(pe.msg_sent, 1);

	partner_chunk(PD_EXT_MANUFACTURER_INFO, 1, 60);
	expect_chunk_request(2, 2);
	ack();
	partner_chunk(PD_EXT_MANUFACTURER_INFO, 2, 60);

	zassert_equal(pe.msg_received, 1, "reassembled message not delivered");
	zassert_equal(pe.last_rx_len, 60);
	zassert_equal(pe.msg_sent, 1, "Chunk Requests reported to the Policy Engine");
	zassert_equal(pe.report_error, 0);
}

/* After an Extended Message, an ordinary message is not marked extended. */
ZTEST(prl_chunking, test_no_extended_bit_leak)
{
	dpm_send_ext();
	ack();
	partner_chunk_request(PD_EXT_MANUFACTURER_INFO, 1);
	ack();
	partner_chunk_request(PD_EXT_MANUFACTURER_INFO, 2);
	ack();

	prl_send_ctrl_msg(&port_dev, PD_PACKET_SOP, PD_CTRL_GET_SOURCE_CAP);
	run(3);
	zassert_equal(tcpc.tx_count, 4);
	zassert_false(tcpc.tx[3].header.extended, "control message marked extended");
}

/* A Hard Reset mid-transfer frees the handler. */
ZTEST(prl_chunking, test_hard_reset_frees_handler)
{
	dpm_send_ext();
	expect_chunk(0, 0);

	alert(TCPC_ALERT_HARD_RESET_RECEIVED);
	run(3);
	prl_hard_reset_complete(&port_dev);
	run(3);

	dpm_send_ext();
	expect_chunk(1, 0);
}

/* Stop every timer before before() zeroes the structs holding them */
static void after(void *f)
{
	ARG_UNUSED(f);

	usbc_timer_stop(&prl_tx.pd_t_tx_timeout);
	usbc_timer_stop(&prl_tx.pd_t_sink_tx);
	usbc_timer_stop(&prl_hr.pd_t_hard_reset_complete);
	usbc_timer_stop(&prl_rch.pd_t_chunk_sender_response);
	usbc_timer_stop(&prl_rch.pd_t_tx);
	usbc_timer_stop(&prl_tch.pd_t_chunk_sender_request);
	usbc_timer_stop(&prl_tch.pd_t_tx);
}

/*
 * The partner sends a message while a chunk is in flight. The handler waits
 * for the chunk's outcome, then gives up; a new message is then reported sent
 * on its own acknowledgment only.
 */
ZTEST(prl_chunking, test_message_during_chunk_waits_for_outcome)
{
	union pd_ext_header ext;

	dpm_send_ext();
	expect_chunk(0, 0);

	partner_ctrl(PD_CTRL_GET_SINK_CAP);
	zassert_equal(pe.ext_not_sent, 0, "gave up before the chunk's outcome");

	ack();
	zassert_equal(pe.ext_not_sent, 1);

	dpm_send_ext_len(10);
	expect_chunk(1, 0);
	ext.raw_value = sys_get_le16(tcpc.tx[1].data);
	zassert_equal(ext.data_size, 10);
	zassert_equal(pe.ext_sent, 0);
	ack();
	zassert_equal(pe.ext_sent, 1);
}

/*
 * The handler gives up on its backstop with a chunk still in flight, and the
 * DPM sends again from the callback. The old chunk's late acknowledgment
 * must not complete the new message.
 */
ZTEST(prl_chunking, test_stale_completion_after_give_up)
{
	union pd_ext_header ext;

	dpm_send_ext();
	expect_chunk(0, 0);

	/* A TCPC slow to report: the Tx state machine's own timeout never fires */
	usbc_timer_stop(&prl_tx.pd_t_tx_timeout);
	pe.retry_on_not_sent = true;
	pe.retry_ret = 1;
	k_msleep(2 * PD_T_TX_TIMEOUT_MS + 10);
	run(3);
	zassert_equal(pe.ext_not_sent, 1, "backstop did not give up");
	zassert_equal(pe.retry_ret, 0);
	zassert_equal(tcpc.tx_count, 1, "replacement sent over the chunk in flight");

	ack();
	zassert_equal(pe.ext_sent, 0, "old acknowledgment completed the replacement");
	expect_chunk(1, 0);
	ext.raw_value = sys_get_le16(tcpc.tx[1].data);
	zassert_equal(ext.data_size, sizeof(retry_payload), "message 1 is not the replacement");

	ack();
	zassert_equal(pe.ext_sent, 1);
}

/*
 * The Rx handler gives up while its Chunk Request is still waiting behind a
 * Policy Engine message. The abandoned request must never be transmitted.
 */
ZTEST(prl_chunking, test_rch_timeout_withdraws_request)
{
	pe_queue_sink_cap();
	expect_sink_cap(0);

	partner_chunk(PD_EXT_MANUFACTURER_INFO, 0, 60);
	zassert_equal(tcpc.tx_count, 1);

	/* Past the backstop; the Sink_Capabilities is never acknowledged */
	k_msleep(2 * PD_T_TX_TIMEOUT_MS + 10);
	run(10);

	zassert_true(pe.report_error >= 1, "Rx handler did not give up");
	zassert_equal(tcpc.tx_count, 1, "abandoned Chunk Request transmitted");
}

/* A Hard Reset during a send tells the DPM it was not sent. */
ZTEST(prl_chunking, test_hard_reset_reports_not_sent)
{
	dpm_send_ext();
	expect_chunk(0, 0);

	alert(TCPC_ALERT_HARD_RESET_RECEIVED);
	run(3);
	zassert_equal(pe.ext_not_sent, 1, "DPM not told");
	zassert_equal(pe.ext_sent, 0);
}

/*
 * A Soft Reset from the partner in the middle of reassembly ends the
 * transfer. A late reassembly error would reach the Policy Engine while it
 * handles the Soft Reset, where any Protocol Error escalates to Hard Reset.
 */
ZTEST(prl_chunking, test_soft_reset_ends_reassembly)
{
	partner_chunk(PD_EXT_MANUFACTURER_INFO, 0, 60);
	expect_chunk_request(0, 1);
	ack();

	partner_ctrl(PD_CTRL_SOFT_RESET);
	k_msleep(PD_T_CHUNK_SENDER_RESPONSE_MAX_MS + 10);
	run(5);
	zassert_equal(pe.report_error, 0, "reassembly error reported after Soft Reset");
}

/* Likewise a Soft Reset during a send: the DPM is told, nothing else sent. */
ZTEST(prl_chunking, test_soft_reset_ends_send)
{
	dpm_send_ext();
	expect_chunk(0, 0);
	ack();

	partner_ctrl(PD_CTRL_SOFT_RESET);
	zassert_equal(pe.ext_not_sent, 1, "DPM not told");
	k_msleep(PD_T_CHUNK_SENDER_REQUEST_MAX_MS + 10);
	run(5);
	zassert_equal(pe.ext_not_sent, 1);
	zassert_equal(tcpc.tx_count, 1);
}

/* A detach during a send tells the DPM straight away, not at the next attach. */
ZTEST(prl_chunking, test_detach_reports_not_sent)
{
	dpm_send_ext();
	expect_chunk(0, 0);

	prl_suspend(&port_dev);
	zassert_equal(pe.ext_not_sent, 1, "DPM not told at detach");
	zassert_equal(pe.ext_sent, 0);
}

/*
 * The final chunk's GoodCRC and the partner's next message reach the
 * Protocol Layer in the same cycle. The message was sent.
 */
ZTEST(prl_chunking, test_final_ack_and_message_same_cycle)
{
	struct pd_msg msg = {0};

	dpm_send_ext_len(10);
	expect_chunk(0, 0);

	msg.header.message_type = PD_CTRL_GET_SINK_CAP;
	partner_queue(&msg);
	alert(TCPC_ALERT_TRANSMIT_MSG_SUCCESS);
	run(3);

	zassert_equal(pe.msg_received, 1);
	zassert_equal(pe.ext_sent, 1, "acknowledged message not reported sent");
	zassert_equal(pe.ext_not_sent, 0, "acknowledged message reported not sent");
}

/* The same with a chunk that is not the last: the receiver moved on. */
ZTEST(prl_chunking, test_middle_ack_and_message_same_cycle)
{
	struct pd_msg msg = {0};

	dpm_send_ext();
	expect_chunk(0, 0);

	msg.header.message_type = PD_CTRL_GET_SINK_CAP;
	partner_queue(&msg);
	alert(TCPC_ALERT_TRANSMIT_MSG_SUCCESS);
	run(3);

	zassert_equal(pe.ext_not_sent, 1);
	zassert_equal(pe.ext_sent, 0);
	zassert_equal(tcpc.tx_count, 1);
}

/* While detached, a send is refused rather than left waiting. */
ZTEST(prl_chunking, test_send_while_detached_refused)
{
	prl_suspend(&port_dev);
	run(3);

	zassert_equal(prl_send_ext_data_msg(&port_dev, PD_PACKET_SOP, PD_EXT_MANUFACTURER_INFO,
					    payload, 10),
		      -ENOTCONN);
	zassert_equal(pe.ext_not_sent, 0);
}

/* A retry from the EXT_MSG_NOT_SENT callback of a Hard Reset is accepted. */
ZTEST(prl_chunking, test_retry_from_hard_reset_callback)
{
	dpm_send_ext();
	expect_chunk(0, 0);

	pe.retry_on_not_sent = true;
	pe.retry_ret = 1;
	alert(TCPC_ALERT_HARD_RESET_RECEIVED);
	run(3);
	zassert_equal(pe.ext_not_sent, 1);
	zassert_equal(pe.retry_ret, 0, "retry refused with %d", pe.retry_ret);

	prl_hard_reset_complete(&port_dev);
	run(5);
	expect_chunk(1, 0);
	ack();
	zassert_equal(pe.ext_sent, 1, "retried message not reported sent");
}

/* Likewise from the callback of an abandoned transfer. */
ZTEST(prl_chunking, test_retry_from_abort_callback)
{
	dpm_send_ext();
	expect_chunk(0, 0);
	ack();

	pe.retry_on_not_sent = true;
	pe.retry_ret = 1;
	partner_ctrl(PD_CTRL_GET_SINK_CAP);
	zassert_equal(pe.ext_not_sent, 1);
	zassert_equal(pe.retry_ret, 0, "retry refused with %d", pe.retry_ret);

	expect_chunk(1, 0);
	ack();
	zassert_equal(pe.ext_sent, 1);
}

/*
 * Two callers race to send: the second runs while the first is between its
 * busy check and marking the message requested. At most one may be
 * accepted, and every accepted message gets exactly one outcome.
 *
 * The first caller stages its message under the Tx handler's lock, where no
 * other thread can run, so the hook stands down. Without the lock, the hook
 * runs the second caller there, and both are accepted.
 */
ZTEST(prl_chunking, test_race_two_callers)
{
	int accepted = 0;
	int ret;

	for (int i = 0; i < sizeof(payload); i++) {
		payload[i] = 0xa0 + i;
	}
	hook.src = payload;
	hook.armed = true;
	ret = prl_send_ext_data_msg(&port_dev, PD_PACKET_SOP, PD_EXT_MANUFACTURER_INFO, payload,
				    sizeof(payload));
	zassert_true(hook.fired || hook.suppressed, "hook never reached");
	if (ret == 0) {
		accepted++;
	}
	if (hook.fired && (hook.ret == 0)) {
		accepted++;
	}

	drive_to_completion();
	zassert_equal(accepted, 1, "%d callers accepted", accepted);
	zassert_equal(pe.ext_sent + pe.ext_not_sent, accepted, "%d outcomes for %d accepted",
		      pe.ext_sent + pe.ext_not_sent, accepted);
}

enum reset_kind {
	HARD_RESET,
	DETACH,
};

/*
 * A caller sends while the Protocol Layer is reset, preempting the reset at
 * each usbc_timer_stop() it reaches in turn, from the first to the last. The
 * send must be refused, or get exactly one outcome; so must one already in
 * flight.
 */
static void race_send_with_reset(enum reset_kind kind, bool in_flight)
{
	for (int n = 0;; n++) {
		int accepted = 0;
		int outcomes;

		if (in_flight) {
			dpm_send_ext();
			expect_chunk(0, 0);
			accepted++;
		}

		hook.src = NULL;
		hook.skip = n;
		hook.armed = true;
		if (kind == HARD_RESET) {
			alert(TCPC_ALERT_HARD_RESET_RECEIVED);
			run(3);
		} else {
			prl_suspend(&port_dev);
		}
		if (!hook.fired) {
			hook.armed = false;
			zassert_true(n > 0, "hook never reached");
			TC_PRINT("%d preemption points\n", n);
			return;
		}
		if (hook.ret == 0) {
			accepted++;
		}

		if (kind == HARD_RESET) {
			prl_hard_reset_complete(&port_dev);
		}
		drive_to_completion();
		outcomes = pe.ext_sent + pe.ext_not_sent;
		zassert_equal(outcomes, accepted,
			      "preempted at stop %d: %d outcomes for %d accepted", n, outcomes,
			      accepted);

		after(NULL);
		before(NULL);
	}
}

ZTEST(prl_chunking, test_race_send_during_reset)
{
	race_send_with_reset(HARD_RESET, false);
}

ZTEST(prl_chunking, test_race_send_during_reset_in_flight)
{
	race_send_with_reset(HARD_RESET, true);
}

ZTEST(prl_chunking, test_race_send_during_detach)
{
	race_send_with_reset(DETACH, true);
}

static void other_detach(void)
{
	prl_suspend(&port_dev);
}

/*
 * A detach while a caller is staging its message. Either the caller sees the
 * port detached, or the detach waits for it and the DPM is told NOT_SENT.
 */
ZTEST(prl_chunking, test_race_detach_during_send)
{
	int accepted = 0;

	hook.src = payload;
	hook.action = other_detach;
	hook.armed = true;
	if (prl_send_ext_data_msg(&port_dev, PD_PACKET_SOP, PD_EXT_MANUFACTURER_INFO, payload,
				  10) == 0) {
		accepted++;
	}
	zassert_true(hook.fired || hook.suppressed, "hook never reached");
	if (!hook.fired) {
		/* The detach waited for the caller to leave its locked region */
		hook.armed = false;
		prl_suspend(&port_dev);
	}
	run(5);
	zassert_equal(pe.ext_sent + pe.ext_not_sent, accepted, "%d outcomes for %d accepted",
		      pe.ext_sent + pe.ext_not_sent, accepted);
}

/*
 * Another caller sends once the Tx handler has released a message, before its
 * outcome is reported. The send is accepted, and the outcomes come in order.
 */
ZTEST(prl_chunking, test_send_before_sent_outcome)
{
	for (int i = 0; i < sizeof(retry_payload); i++) {
		retry_payload[i] = 0x50 + i;
	}
	dpm_send_ext_len(10);
	expect_chunk(0, 0);

	pe.send_before_outcome = true;
	ack();
	zassert_equal(pe.before_ret, 0, "refused with %d", pe.before_ret);
	zassert_equal(pe.outcomes_before, 0);
	zassert_equal(pe.ext_sent, 1);

	expect_chunk(1, 0);
	zassert_mem_equal(tcpc.tx[1].data + 2, retry_payload, sizeof(retry_payload));
	ack();
	zassert_equal(pe.ext_sent, 2);
	zassert_equal(pe.ext_not_sent, 0);
}

/* The same with the outcome of a message cut short by a Hard Reset */
ZTEST(prl_chunking, test_send_before_not_sent_outcome)
{
	for (int i = 0; i < sizeof(retry_payload); i++) {
		retry_payload[i] = 0x50 + i;
	}
	dpm_send_ext();
	expect_chunk(0, 0);

	pe.send_before_outcome = true;
	alert(TCPC_ALERT_HARD_RESET_RECEIVED);
	run(3);
	zassert_equal(pe.before_ret, 0, "refused with %d", pe.before_ret);
	zassert_equal(pe.outcomes_before, 0);
	zassert_equal(pe.ext_not_sent, 1);

	prl_hard_reset_complete(&port_dev);
	run(5);
	expect_chunk(1, 0);
	zassert_mem_equal(tcpc.tx[1].data + 2, retry_payload, sizeof(retry_payload));
	ack();
	zassert_equal(pe.ext_sent, 1);
	zassert_equal(pe.ext_not_sent, 1);
}

/*
 * An error in the first chunk of a message is reported against that chunk's
 * packet type, not the one the previous transfer used.
 */
ZTEST(prl_chunking, test_first_chunk_error_packet_type)
{
	struct pd_msg msg = {0};
	union pd_ext_header ext = {.chunked = 1, .chunk_number = 0, .data_size = 4};

	/* A whole Extended Message from the cable plug */
	msg.header.message_type = PD_EXT_MANUFACTURER_INFO;
	msg.header.extended = 1;
	msg.header.number_of_data_objects = 2;
	sys_put_le16(ext.raw_value, msg.data);
	msg.len = 6;
	cable_send(&msg);
	zassert_equal(pe.msg_received, 1);
	zassert_equal(pe.report_error, 0);

	/* Then a first chunk from the port partner, numbered 1 */
	partner_chunk(PD_EXT_MANUFACTURER_INFO, 1, 60);
	zassert_equal(pe.report_error, 1);
	zassert_equal(pe.last_error, ERR_CHUNKING);
	zassert_equal(pe.last_error_type, PD_PACKET_SOP, "reported against packet type %d",
		      pe.last_error_type);
}

/*
 * A Chunk Request from the cable plug during a transfer to the port partner
 * is not the partner's. The transfer waits for the partner's request.
 */
ZTEST(prl_chunking, test_cable_chunk_request_ignored)
{
	struct pd_msg msg;

	dpm_send_ext();
	expect_chunk(0, 0);
	ack();

	make_chunk_request(&msg, PD_EXT_MANUFACTURER_INFO, 1);
	cable_send(&msg);
	zassert_equal(tcpc.tx_count, 1, "chunk sent on the cable plug's request");

	partner_chunk_request(PD_EXT_MANUFACTURER_INFO, 1);
	expect_chunk(1, 1);
	ack();
	partner_chunk_request(PD_EXT_MANUFACTURER_INFO, 2);
	expect_chunk(2, 2);
	ack();
	zassert_equal(pe.ext_sent, 1);
	zassert_equal(pe.ext_not_sent, 0);
	zassert_equal(pe.report_error, 0);
}

/*
 * The partner starts a chunked message while the Tx handler's first chunk
 * waits behind a Policy Engine message in flight. The Rx handler's Chunk
 * Request finds the chunk slot taken, until the Tx handler withdraws its
 * chunk. It waits for the slot, and the partner's message is received.
 */
ZTEST(prl_chunking, test_chunk_request_waits_for_slot)
{
	pe_queue_sink_cap();
	expect_sink_cap(0);
	dpm_send_ext();
	zassert_equal(tcpc.tx_count, 1);

	partner_chunk(PD_EXT_MANUFACTURER_INFO, 0, 60);
	zassert_equal(pe.report_error, 0, "slot taken reported as error %d", pe.last_error);
	zassert_equal(pe.ext_not_sent, 1, "transfer not abandoned");
	zassert_equal(tcpc.tx_count, 1, "sent over the message in flight");

	ack();
	zassert_equal(pe.msg_sent, 1);
	expect_chunk_request(1, 1);
	ack();
	partner_chunk(PD_EXT_MANUFACTURER_INFO, 1, 60);
	expect_chunk_request(2, 2);
	ack();
	partner_chunk(PD_EXT_MANUFACTURER_INFO, 2, 60);

	zassert_equal(pe.msg_received, 1, "partner's message not received");
	zassert_equal(pe.last_rx_len, 60);
	zassert_equal(tcpc.tx_count, 3, "withdrawn chunk sent");
	zassert_equal(pe.report_error, 0);
}

ZTEST_SUITE(prl_chunking, NULL, NULL, before, after, NULL);
