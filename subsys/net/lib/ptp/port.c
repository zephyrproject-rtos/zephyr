/*
 * Copyright (c) 2024 BayLibre SAS
 * Copyright (c) 2026 Philipp Steiner
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(ptp_port, CONFIG_PTP_LOG_LEVEL);

#include <zephyr/kernel.h>
#include <zephyr/drivers/ptp_clock.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/ptp.h>
#include <zephyr/net/ptp_time.h>
#include <zephyr/random/random.h>

#include "btca.h"
#include "clock.h"
#include "port.h"
#include "msg.h"
#include "tlv.h"
#include "transport.h"

#define DEFAULT_LOG_MSG_INTERVAL (0x7F)

/* Sanity bounds for message intervals advertised by a remote PTP Instance. The
 * values are used as shift counts when arming the timers, so they must never be
 * adopted unchecked.
 */
#define PTP_LOG_MSG_INTERVAL_MIN (-10)
#define PTP_LOG_MSG_INTERVAL_MAX 22

#define PORT_DELAY_REQ_CLEAR_TO (3 * NSEC_PER_SEC)

#define PTP_LOG_MIN_PDELAY_REQ_INTERVAL_MIN (-7)
#define PTP_LOG_MIN_PDELAY_REQ_INTERVAL_MAX 5

#define PORT_LINK_UP	     BIT(0)
#define PORT_LINK_DOWN	     BIT(1)
#define PORT_LINK_CHANGED    BIT(2)
#define PORT_LINK_EVENT_MASK (NET_EVENT_IF_DOWN | NET_EVENT_IF_UP)

static struct ptp_port ports[CONFIG_PTP_NUM_PORTS];
static struct k_mem_slab foreign_tts_slab;
#if CONFIG_PTP_FOREIGN_TIME_TRANSMITTER_FEATURE
BUILD_ASSERT(CONFIG_PTP_FOREIGN_TIME_TRANSMITTER_RECORD_SIZE >= 5 * CONFIG_PTP_NUM_PORTS,
	     "PTP_FOREIGN_TIME_TRANSMITTER_RECORD_SIZE is smaller than expected!");

K_MEM_SLAB_DEFINE_STATIC_TYPE(foreign_tts_slab, struct ptp_foreign_tt_clock,
			      CONFIG_PTP_FOREIGN_TIME_TRANSMITTER_RECORD_SIZE);
#endif

/* Announce messages kept in the foreign timeTransmitter records come from the
 * same pool as every other message. They may take half of it, so that senders
 * of Announce messages cannot use up the messages needed to receive and send.
 */
#define FOREIGN_MSGS_MAX (CONFIG_PTP_MSG_POLL_SIZE / 2)

BUILD_ASSERT(FOREIGN_MSGS_MAX >= FOREIGN_TIME_TRANSMITTER_THRESHOLD,
	     "PTP_MSG_POLL_SIZE is too small to qualify a foreign timeTransmitter!");

/* Number of messages kept in the foreign timeTransmitter records of all ports. */
static int foreign_msgs_count;

char str_port_id[] = "FF:FF:FF:FF:FF:FF:FF:FF-FFFF";

static void port_pdelay_clear_exchange(struct ptp_port *port);
static void port_pdelay_clear_request_exchange(struct ptp_port *port);
static void port_pdelay_clear_response_exchange(struct ptp_port *port);
static void port_pdelay_try_complete(struct ptp_port *port);

const char *port_id_str(struct ptp_port_id *port_id)
{
	uint8_t *pid = port_id->clk_id.id;

	snprintk(str_port_id, sizeof(str_port_id), "%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X-%04X",
		 pid[0],
		 pid[1],
		 pid[2],
		 pid[3],
		 pid[4],
		 pid[5],
		 pid[6],
		 pid[7],
		 port_id->port_number);

	return str_port_id;
}

static const char *port_state_str(enum ptp_port_state state)
{
	static const char * const states[] = {
		[PTP_PS_INITIALIZING]	      = "INITIALIZING",
		[PTP_PS_FAULTY]		      = "FAULTY",
		[PTP_PS_DISABLED]	      = "DISABLED",
		[PTP_PS_LISTENING]	      = "LISTENING",
		[PTP_PS_PRE_TIME_TRANSMITTER] = "PRE TIME TRANSMITTER",
		[PTP_PS_TIME_TRANSMITTER]     = "TIME TRANSMITTER",
		[PTP_PS_GRAND_MASTER]	      = "GRAND MASTER",
		[PTP_PS_PASSIVE]	      = "PASSIVE",
		[PTP_PS_UNCALIBRATED]	      = "UNCALIBRATED",
		[PTP_PS_TIME_RECEIVER]	      = "TIME RECEIVER",
	};

	return states[state];
}

static int port_msg_send(struct ptp_port *port, struct ptp_msg *msg, enum ptp_socket idx)
{
	ptp_msg_pre_send(msg);

	return ptp_transport_send(port, msg, idx);
}

static int port_msg_sendto(struct ptp_port *port, struct ptp_msg *msg, enum ptp_socket idx)
{
	ptp_msg_pre_send(msg);

	return ptp_transport_sendto(port, msg, idx);
}

#if defined(CONFIG_PTP_NETWORK_MODE_HYBRID)
static void port_hybrid_fallback_reset(struct ptp_port *port __maybe_unused)
{
#if !defined(CONFIG_PTP_NETWORK_MODE_HYBRID_NO_FALLBACK)
	port->hybrid_unanswered = 0;
	port->hybrid_fallback_active = false;
#endif
}

static void port_hybrid_tt_addr_update(struct ptp_port *port, struct ptp_msg *msg)
{
#if !defined(CONFIG_PTP_NETWORK_MODE_HYBRID_NO_FALLBACK)
	if (!port->tt_addr_valid ||
	    !ptp_port_id_eq(&port->tt_id, &msg->header.src_port_id)) {
		/* A new timeTransmitter was selected, give unicast Delay_Req
		 * messages another try.
		 */
		port->tt_id = msg->header.src_port_id;
		port_hybrid_fallback_reset(port);
	}
#endif

	memcpy(&port->tt_addr, &msg->addr, sizeof(port->tt_addr));
	port->tt_addr_valid = true;
}

static void port_hybrid_tt_addr_invalidate(struct ptp_port *port)
{
	port->tt_addr_valid = false;
	port_hybrid_fallback_reset(port);
}

static void port_hybrid_tt_addr_from_best(struct ptp_port *port)
{
	struct ptp_msg *last = NULL;

	/* The Announce that made a timeTransmitter the best one came before its
	 * selection, so port_announce_msg_process() did not take its address.
	 * Take it from the latest Announce of its record.
	 */
	if (port->best != NULL) {
		last = (struct ptp_msg *)k_fifo_peek_tail(&port->best->messages);
	}

	if (last == NULL) {
		port_hybrid_tt_addr_invalidate(port);
		return;
	}

	port_hybrid_tt_addr_update(port, last);
}

static void port_hybrid_delay_resp_received(struct ptp_port *port __maybe_unused)
{
#if !defined(CONFIG_PTP_NETWORK_MODE_HYBRID_NO_FALLBACK)
	port->hybrid_unanswered = 0;
#endif
}

static bool port_hybrid_delay_req_prepare(struct ptp_port *port, struct ptp_msg *msg)
{
	if (!port->tt_addr_valid) {
		return false;
	}

#if !defined(CONFIG_PTP_NETWORK_MODE_HYBRID_NO_FALLBACK)
	if (port->hybrid_fallback_active) {
		return false;
	}

	if (port->hybrid_unanswered >= CONFIG_PTP_HYBRID_FALLBACK_ATTEMPTS) {
		LOG_WRN("Port %d timeTransmitter does not respond to unicast Delay_Req, "
			"falling back to multicast",
			port->port_ds.id.port_number);
		port->hybrid_fallback_active = true;
		return false;
	}
#endif

	msg->header.flags[0] |= PTP_MSG_UNICAST_FLAG;
	memcpy(&msg->addr, &port->tt_addr, sizeof(msg->addr));

	return true;
}

static void port_hybrid_delay_req_sent(struct ptp_port *port __maybe_unused)
{
#if !defined(CONFIG_PTP_NETWORK_MODE_HYBRID_NO_FALLBACK)
	port->hybrid_unanswered++;
#endif
}
#else
static void port_hybrid_tt_addr_update(struct ptp_port *port __unused, struct ptp_msg *msg __unused)
{
}

static void port_hybrid_tt_addr_invalidate(struct ptp_port *port __unused)
{
}

static void port_hybrid_tt_addr_from_best(struct ptp_port *port __unused)
{
}

static void port_hybrid_delay_resp_received(struct ptp_port *port __unused)
{
}

static bool port_hybrid_delay_req_prepare(struct ptp_port *port __unused,
					  struct ptp_msg *msg __unused)
{
	return false;
}

static void port_hybrid_delay_req_sent(struct ptp_port *port __unused)
{
}
#endif /* CONFIG_PTP_NETWORK_MODE_HYBRID */

static void port_timer_set_timeout(struct k_timer *timer, uint8_t factor, int8_t log_seconds)
{
	uint64_t timeout = log_seconds < 0 ?
		((uint64_t)NSEC_PER_SEC * factor) >> -log_seconds :
		((uint64_t)NSEC_PER_SEC * factor) << log_seconds;

	k_timer_start(timer, K_NSEC(timeout), K_NO_WAIT);
}

static void port_timer_set_timeout_random(struct k_timer *timer,
					  int min_factor,
					  int span,
					  int log_seconds)
{
	uint64_t timeout, random_ns;

	if (log_seconds < 0) {
		timeout = ((uint64_t)NSEC_PER_SEC * min_factor) >> -log_seconds;
		random_ns = ((uint64_t)span * NSEC_PER_SEC) >> -log_seconds;
	} else {
		timeout = ((uint64_t)NSEC_PER_SEC * min_factor) << log_seconds;
		random_ns = ((uint64_t)span * NSEC_PER_SEC) << log_seconds;
	}

	timeout = (uint64_t)(timeout + (random_ns * (sys_rand32_get() % (1 << 15) + 1) >> 15));
	k_timer_start(timer, K_NSEC(timeout), K_NO_WAIT);
}

static void port_synchronize(struct ptp_port *port,
			     struct net_ptp_time ingress_ts,
			     struct net_ptp_time origin_ts,
			     ptp_timeinterval correction1,
			     ptp_timeinterval correction2,
			     bool ingress_ts_valid)
{
	uint64_t t1, t2, t1c;

	t1 = origin_ts.second * NSEC_PER_SEC + origin_ts.nanosecond;
	t2 = ingress_ts.second * NSEC_PER_SEC + ingress_ts.nanosecond;
	t1c = t1 + (correction1 >> 16) + (correction2 >> 16);

	ptp_clock_sync_interval_set(port->port_ds.log_sync_interval);

	if (port->port_ds.delay_mechanism != PTP_DM_P2P) {
		ptp_clock_synchronize(t2, t1c, ingress_ts_valid);
	} else if (port->mean_link_delay_valid) {
		ptp_clock_synchronize_with_delay(t2, t1c, port->port_ds.mean_link_delay,
						 ingress_ts_valid);
	} else {
		LOG_DBG("Port %d has no valid peer delay, Sync not used",
			port->port_ds.id.port_number);
	}

	port_timer_set_timeout(&port->timers.sync,
			       port->port_ds.announce_receipt_timeout,
			       port->port_ds.log_sync_interval);
}

static void port_ds_init(struct ptp_port *port)
{
	struct ptp_port_ds *ds = &port->port_ds;
	const struct ptp_default_ds *dds = ptp_clock_default_ds();

	memcpy(&ds->id.clk_id, &dds->clk_id, sizeof(ptp_clk_id));
	ds->id.port_number = dds->n_ports + 1;

	ds->state			= PTP_PS_INITIALIZING;
	ds->log_min_delay_req_interval	= CONFIG_PTP_MIN_DELAY_REQ_LOG_INTERVAL;
	ds->log_announce_interval	= CONFIG_PTP_ANNOUNCE_LOG_INTERVAL;
	ds->announce_receipt_timeout	= CONFIG_PTP_ANNOUNCE_RECV_TIMEOUT;
	ds->log_sync_interval		= CONFIG_PTP_SYNC_LOG_INTERVAL;
	ds->delay_mechanism		= CONFIG_PTP_DELAY_MECHANISM;
	ds->log_min_pdelay_req_interval = CONFIG_PTP_MIN_PDELAY_REQ_LOG_INTERVAL;
	ds->version			= PTP_VERSION;
	ds->delay_asymmetry		= 0;
}

static bool port_pdelay_active(struct ptp_port *port)
{
	if (port->port_ds.delay_mechanism != PTP_DM_P2P) {
		return false;
	}

	switch (ptp_port_state(port)) {
	case PTP_PS_LISTENING:
	case PTP_PS_PRE_TIME_TRANSMITTER:
	case PTP_PS_TIME_TRANSMITTER:
	case PTP_PS_GRAND_MASTER:
	case PTP_PS_PASSIVE:
	case PTP_PS_UNCALIBRATED:
	case PTP_PS_TIME_RECEIVER:
		return true;
	default:
		return false;
	}
}

static bool port_timestamp_is_missing(const struct net_ptp_time *ts)
{
	return ts->second == UINT64_MAX || (ts->second == 0 && ts->nanosecond == 0);
}

static int64_t port_timestamp_to_ns(const struct net_ptp_time *ts)
{
	return (int64_t)(ts->second * NSEC_PER_SEC + ts->nanosecond);
}

static void port_pdelay_reset_measurement(struct ptp_port *port)
{
	port->port_ds.mean_link_delay = 0;
	port->mean_link_delay_valid = false;
	port->neighbor_rate_ratio = 1.0;
	port->neighbor_rate_ratio_valid = false;
	port->pdelay_prev_resp_origin_ns = 0;
	port->pdelay_prev_resp_ingress_ns = 0;
	port->pdelay_prev_rate_sample_valid = false;
}

static void port_pdelay_schedule(struct ptp_port *port)
{
	if (!port_pdelay_active(port)) {
		return;
	}

	port_timer_set_timeout_random(&port->timers.pdelay, 0, 2,
				      port->port_ds.log_min_pdelay_req_interval);
}

static void port_pdelay_clear_request_exchange(struct ptp_port *port)
{
	net_if_unregister_timestamp_cb(&port->pdelay_req_ts_cb);

	if (port->last_pdelay_req_sent != NULL) {
		ptp_msg_unref(port->last_pdelay_req_sent);
		port->last_pdelay_req_sent = NULL;
	}

	if (port->last_pdelay_resp != NULL) {
		ptp_msg_unref(port->last_pdelay_resp);
		port->last_pdelay_resp = NULL;
	}

	if (port->last_pdelay_resp_fup != NULL) {
		ptp_msg_unref(port->last_pdelay_resp_fup);
		port->last_pdelay_resp_fup = NULL;
	}

	port->pdelay_req_sequence_id = 0;
}

static void port_pdelay_clear_response_exchange(struct ptp_port *port)
{
	net_if_unregister_timestamp_cb(&port->pdelay_resp_ts_cb);

	if (port->last_pdelay_req_received != NULL) {
		ptp_msg_unref(port->last_pdelay_req_received);
		port->last_pdelay_req_received = NULL;
	}
}

static void port_pdelay_clear_exchange(struct ptp_port *port)
{
	port_pdelay_clear_request_exchange(port);
	port_pdelay_clear_response_exchange(port);
}

static void port_pdelay_try_complete(struct ptp_port *port)
{
	struct ptp_msg *req = port->last_pdelay_req_sent;
	struct ptp_msg *resp = port->last_pdelay_resp;
	struct ptp_msg *fup = port->last_pdelay_resp_fup;
	int64_t t1, t2, t3, t4;

	if (req == NULL || resp == NULL || fup == NULL) {
		return;
	}

	if (!port_pdelay_active(port)) {
		port_pdelay_clear_request_exchange(port);
		return;
	}

	if (port_timestamp_is_missing(&req->timestamp.host)) {
		return;
	}

	if (!resp->rx_timestamp_valid || port_timestamp_is_missing(&resp->timestamp.host)) {
		LOG_WRN("Port %d missing RX timestamp for Pdelay_Resp sequence %u",
			port->port_ds.id.port_number, resp->header.sequence_id);
		port_pdelay_clear_request_exchange(port);
		return;
	}

	if (resp->header.sequence_id != port->pdelay_req_sequence_id ||
	    fup->header.sequence_id != port->pdelay_req_sequence_id ||
	    !ptp_port_id_eq(&resp->pdelay_resp.req_port_id, &port->port_ds.id) ||
	    !ptp_port_id_eq(&fup->pdelay_resp_follow_up.req_port_id, &port->port_ds.id) ||
	    !ptp_port_id_eq(&resp->header.src_port_id, &fup->header.src_port_id)) {
		LOG_DBG("Port %d discards stale Pdelay exchange sequence %u",
			port->port_ds.id.port_number, port->pdelay_req_sequence_id);
		port_pdelay_clear_request_exchange(port);
		return;
	}

	t1 = port_timestamp_to_ns(&req->timestamp.host);
	t2 = port_timestamp_to_ns(&resp->timestamp.protocol);
	t3 = port_timestamp_to_ns(&fup->timestamp.protocol);
	t4 = port_timestamp_to_ns(&resp->timestamp.host);

	if (ptp_clock_pdelay(port, t1, t2, t3, t4, resp->header.correction,
			     fup->header.correction) < 0) {
		LOG_DBG("Port %d rejected Pdelay sample sequence %u", port->port_ds.id.port_number,
			port->pdelay_req_sequence_id);
	}

	port_pdelay_clear_request_exchange(port);
}

static void port_delay_req_timestamp_cb(struct net_pkt *pkt)
{
	struct ptp_port *port = ptp_clock_port_from_iface(pkt->iface);
	struct ptp_msg *req, *msg = ptp_msg_from_pkt(pkt);
	sys_snode_t *iter, *last = NULL;

	if (!port || !msg) {
		return;
	}

	msg->header.src_port_id.port_number = net_ntohs(msg->header.src_port_id.port_number);

	if (!ptp_port_id_eq(&port->port_ds.id, &msg->header.src_port_id) ||
	    ptp_msg_type(msg) != PTP_MSG_DELAY_REQ) {
		return;
	}

	for (iter = sys_slist_peek_head(&port->delay_req_list);
	     iter;
	     iter = sys_slist_peek_next(iter), last = iter) {

		req =  CONTAINER_OF(iter, struct ptp_msg, node);

		if (req->header.sequence_id != msg->header.sequence_id) {
			continue;
		}

		if (pkt->timestamp.second == UINT64_MAX ||
		    (pkt->timestamp.second == 0 && pkt->timestamp.nanosecond == 0)) {
			net_if_unregister_timestamp_cb(&port->delay_req_ts_cb);
			sys_slist_remove(&port->delay_req_list, last, iter);
			ptp_msg_unref(req);
			return;
		}

		req->timestamp.host._sec.high = pkt->timestamp._sec.high;
		req->timestamp.host._sec.low = pkt->timestamp._sec.low;
		req->timestamp.host.nanosecond = pkt->timestamp.nanosecond;

		LOG_DBG("Port %d registered timestamp for %d Delay_Req",
			port->port_ds.id.port_number,
			net_ntohs(msg->header.sequence_id));

		if (iter == sys_slist_peek_tail(&port->delay_req_list)) {
			net_if_unregister_timestamp_cb(&port->delay_req_ts_cb);
		}
	}
}

static void port_pdelay_req_timestamp_cb(struct net_pkt *pkt)
{
	struct ptp_port *port = ptp_clock_port_from_iface(pkt->iface);
	struct ptp_msg *msg = ptp_msg_from_pkt(pkt);
	struct ptp_port_id src_port_id;
	uint16_t pdelay_seq;

	if (port == NULL || msg == NULL) {
		return;
	}

	if (ptp_msg_type(msg) != PTP_MSG_PDELAY_REQ) {
		return;
	}

	src_port_id = msg->header.src_port_id;
	src_port_id.port_number = net_ntohs(src_port_id.port_number);
	pdelay_seq = net_ntohs(msg->header.sequence_id);

	if (!ptp_port_id_eq(&port->port_ds.id, &src_port_id) ||
	    port->last_pdelay_req_sent == NULL ||
	    pdelay_seq != port->pdelay_req_sequence_id) {
		return;
	}

	net_if_unregister_timestamp_cb(&port->pdelay_req_ts_cb);

	if (port_timestamp_is_missing(&pkt->timestamp)) {
		LOG_WRN("Port %d missing TX timestamp for Pdelay_Req sequence %u",
			port->port_ds.id.port_number, pdelay_seq);
		port_pdelay_clear_request_exchange(port);
		return;
	}

	port->last_pdelay_req_sent->timestamp.host._sec.high = pkt->timestamp._sec.high;
	port->last_pdelay_req_sent->timestamp.host._sec.low = pkt->timestamp._sec.low;
	port->last_pdelay_req_sent->timestamp.host.nanosecond = pkt->timestamp.nanosecond;

	LOG_DBG("Port %d registered timestamp for %u Pdelay_Req", port->port_ds.id.port_number,
		pdelay_seq);

	port_pdelay_try_complete(port);
}

static void port_sync_timestamp_cb(struct net_pkt *pkt)
{
	struct ptp_port *port = ptp_clock_port_from_iface(pkt->iface);
	struct ptp_msg *msg = ptp_msg_from_pkt(pkt);
	struct ptp_port_id src_port_id;
	uint16_t sync_seq;
	int ret;

	if (!port || !msg) {
		return;
	}

	if (ptp_msg_type(msg) != PTP_MSG_SYNC) {
		return;
	}

	src_port_id = msg->header.src_port_id;
	src_port_id.port_number = net_ntohs(src_port_id.port_number);
	sync_seq = net_ntohs(msg->header.sequence_id);

	if (!ptp_port_id_eq(&port->port_ds.id, &src_port_id)) {
		return;
	}

	if (!port->sync_fup_pending || sync_seq != port->sync_fup_sequence_id) {
		LOG_DBG("Port %d ignores Sync TX timestamp for sequence %u (pending %u)",
			port->port_ds.id.port_number,
			sync_seq,
			port->sync_fup_sequence_id);
		return;
	}

	net_if_unregister_timestamp_cb(&port->sync_ts_cb);

	if (ptp_port_state(port) != PTP_PS_TIME_TRANSMITTER &&
	    ptp_port_state(port) != PTP_PS_GRAND_MASTER) {
		port->sync_fup_pending = false;
		port->seq_id.sync++;
		return;
	}

	if (pkt->timestamp.second == UINT64_MAX ||
	    (pkt->timestamp.second == 0 && pkt->timestamp.nanosecond == 0)) {
		LOG_WRN("Port %d missing TX timestamp for Sync sequence %u, skipping Follow_Up",
			port->port_ds.id.port_number, sync_seq);
		port->sync_fup_pending = false;
		port->seq_id.sync++;
		return;
	}

	const struct ptp_default_ds *dds = ptp_clock_default_ds();
	const struct ptp_time_prop_ds *tpds = ptp_clock_time_prop_ds();
	struct ptp_msg *resp = ptp_msg_alloc();

	if (!resp) {
		LOG_WRN("Port %d failed to allocate Follow_Up message for sequence %u",
			port->port_ds.id.port_number, sync_seq);
		port->sync_fup_pending = false;
		port->seq_id.sync++;
		return;
	}

	resp->header.type_major_sdo_id = PTP_MSG_FOLLOW_UP;
	resp->header.version	       = PTP_VERSION;
	resp->header.msg_length	       = sizeof(struct ptp_follow_up_msg);
	resp->header.domain_number     = dds->domain;
	resp->header.flags[1]	       = tpds->flags;
	resp->header.src_port_id       = port->port_ds.id;
	resp->header.sequence_id       = sync_seq;
	resp->header.log_msg_interval  = port->port_ds.log_sync_interval;

	resp->follow_up.precise_origin_timestamp.seconds_high = pkt->timestamp._sec.high;
	resp->follow_up.precise_origin_timestamp.seconds_low = pkt->timestamp._sec.low;
	resp->follow_up.precise_origin_timestamp.nanoseconds = pkt->timestamp.nanosecond;

	ret = port_msg_send(port, resp, PTP_SOCKET_GENERAL);
	ptp_msg_unref(resp);

	if (ret < 0) {
		LOG_WRN("Port %d failed sending Follow_Up for sequence %u",
			port->port_ds.id.port_number, sync_seq);
	} else {
		LOG_DBG("Port %d sends Follow_Up message", port->port_ds.id.port_number);
	}

	port->sync_fup_pending = false;
	port->seq_id.sync++;
}

static void port_pdelay_resp_timestamp_cb(struct net_pkt *pkt)
{
	const struct ptp_default_ds *dds;
	const struct ptp_time_prop_ds *tpds;
	struct ptp_port *port = ptp_clock_port_from_iface(pkt->iface);
	struct ptp_msg *msg = ptp_msg_from_pkt(pkt);
	struct ptp_port_id src_port_id;
	struct ptp_msg *req;
	struct ptp_msg *fup;
	uint16_t pdelay_seq;
	int ret;

	if (port == NULL || msg == NULL) {
		return;
	}

	if (ptp_msg_type(msg) != PTP_MSG_PDELAY_RESP) {
		return;
	}

	src_port_id = msg->header.src_port_id;
	src_port_id.port_number = net_ntohs(src_port_id.port_number);
	pdelay_seq = net_ntohs(msg->header.sequence_id);

	if (!ptp_port_id_eq(&port->port_ds.id, &src_port_id)) {
		return;
	}

	req = port->last_pdelay_req_received;
	if (req == NULL || req->header.sequence_id != pdelay_seq || !port_pdelay_active(port)) {
		LOG_DBG("Port %d ignores stale Pdelay_Resp TX timestamp for sequence %u",
			port->port_ds.id.port_number, pdelay_seq);
		return;
	}

	net_if_unregister_timestamp_cb(&port->pdelay_resp_ts_cb);

	if (port_timestamp_is_missing(&pkt->timestamp)) {
		LOG_WRN("Port %d missing TX timestamp for Pdelay_Resp sequence %u",
			port->port_ds.id.port_number, pdelay_seq);
		port_pdelay_clear_response_exchange(port);
		return;
	}

	fup = ptp_msg_alloc();
	if (fup == NULL) {
		port_pdelay_clear_response_exchange(port);
		return;
	}

	dds = ptp_clock_default_ds();
	tpds = ptp_clock_time_prop_ds();

	fup->header.type_major_sdo_id = PTP_MSG_PDELAY_RESP_FOLLOW_UP;
	fup->header.version = PTP_VERSION;
	fup->header.msg_length = sizeof(struct ptp_pdelay_resp_follow_up_msg);
	fup->header.domain_number = dds->domain;
	fup->header.flags[1] = tpds->flags;
	fup->header.src_port_id = port->port_ds.id;
	fup->header.sequence_id = req->header.sequence_id;
	fup->header.log_msg_interval = DEFAULT_LOG_MSG_INTERVAL;

	fup->pdelay_resp_follow_up.resp_origin_timestamp.seconds_high = pkt->timestamp._sec.high;
	fup->pdelay_resp_follow_up.resp_origin_timestamp.seconds_low = pkt->timestamp._sec.low;
	fup->pdelay_resp_follow_up.resp_origin_timestamp.nanoseconds = pkt->timestamp.nanosecond;
	fup->pdelay_resp_follow_up.req_port_id = req->header.src_port_id;

	ret = port_msg_send(port, fup, PTP_SOCKET_GENERAL);
	ptp_msg_unref(fup);

	if (ret < 0) {
		LOG_WRN("Port %d failed sending Pdelay_Resp_Follow_Up for sequence %u",
			port->port_ds.id.port_number, pdelay_seq);
	} else {
		LOG_DBG("Port %d sends Pdelay_Resp_Follow_Up message",
			port->port_ds.id.port_number);
	}

	port_pdelay_clear_response_exchange(port);
}

static int port_announce_msg_transmit(struct ptp_port *port)
{
	const struct ptp_parent_ds *pds = ptp_clock_parent_ds();
	const struct ptp_current_ds *cds = ptp_clock_current_ds();
	const struct ptp_default_ds *dds = ptp_clock_default_ds();
	const struct ptp_time_prop_ds *tpds = ptp_clock_time_prop_ds();
	struct ptp_msg *msg = ptp_msg_alloc();
	int ret;

	if (!msg) {
		return -ENOMEM;
	}

	msg->header.type_major_sdo_id = PTP_MSG_ANNOUNCE;
	msg->header.version	      = PTP_VERSION;
	msg->header.msg_length	      = sizeof(struct ptp_announce_msg);
	msg->header.domain_number     = dds->domain;
	msg->header.flags[1]	      = tpds->flags;
	msg->header.src_port_id	      = port->port_ds.id;
	msg->header.sequence_id	      = port->seq_id.announce++;
	msg->header.log_msg_interval  = port->port_ds.log_announce_interval;

	msg->announce.current_utc_offset = tpds->current_utc_offset;
	msg->announce.gm_priority1	 = pds->gm_priority1;
	msg->announce.gm_clk_quality	 = pds->gm_clk_quality;
	msg->announce.gm_priority2	 = pds->gm_priority2;
	msg->announce.gm_id		 = pds->gm_id;
	msg->announce.steps_rm		 = cds->steps_rm;
	msg->announce.time_src		 = tpds->time_src;

	ret = port_msg_send(port, msg, PTP_SOCKET_GENERAL);
	ptp_msg_unref(msg);

	if (ret < 0) {
		return -EFAULT;
	}

	LOG_DBG("Port %d sends Announce message", port->port_ds.id.port_number);
	return 0;
}

static int port_delay_req_msg_transmit(struct ptp_port *port)
{
	const struct ptp_default_ds *dds = ptp_clock_default_ds();
	struct ptp_msg *msg = ptp_msg_alloc();
	int ret;

	if (!msg) {
		return -ENOMEM;
	}

	msg->header.type_major_sdo_id = PTP_MSG_DELAY_REQ;
	msg->header.version	      = PTP_VERSION;
	msg->header.msg_length	      = sizeof(struct ptp_delay_req_msg);
	msg->header.domain_number     = dds->domain;
	msg->header.src_port_id	      = port->port_ds.id;
	msg->header.sequence_id	      = port->seq_id.delay++;
	msg->header.log_msg_interval  = DEFAULT_LOG_MSG_INTERVAL;
	msg->local_uptime_ms = k_uptime_get();

	net_if_register_timestamp_cb(&port->delay_req_ts_cb, NULL, port->iface,
				     port_delay_req_timestamp_cb);

	if (IS_ENABLED(CONFIG_PTP_IEEE_802_3_PROTOCOL)) {
		const struct device *phc = net_eth_get_ptp_clock(port->iface);

		if (!phc || ptp_clock_get(phc, &msg->timestamp.host)) {
			int64_t current = k_uptime_get();

			msg->timestamp.host.second = (uint64_t)(current / MSEC_PER_SEC);
			msg->timestamp.host.nanosecond = (current % MSEC_PER_SEC) * NSEC_PER_MSEC;
		}
	}

	sys_slist_append(&port->delay_req_list, &msg->node);
	if (port_hybrid_delay_req_prepare(port, msg)) {
		ret = port_msg_sendto(port, msg, PTP_SOCKET_EVENT);
		if (ret >= 0) {
			port_hybrid_delay_req_sent(port);
		}
	} else {
		ret = port_msg_send(port, msg, PTP_SOCKET_EVENT);
	}
	if (ret < 0) {
		sys_slist_find_and_remove(&port->delay_req_list, &msg->node);
		ptp_msg_unref(msg);
		return -EFAULT;
	}

	LOG_DBG("Port %d sends Delay_Req message", port->port_ds.id.port_number);
	return 0;
}

static int port_pdelay_req_msg_transmit(struct ptp_port *port)
{
	const struct ptp_default_ds *dds = ptp_clock_default_ds();
	struct ptp_msg *msg = ptp_msg_alloc();
	int ret;

	if (msg == NULL) {
		return -ENOMEM;
	}

	msg->header.type_major_sdo_id = PTP_MSG_PDELAY_REQ;
	msg->header.version = PTP_VERSION;
	msg->header.msg_length = sizeof(struct ptp_pdelay_req_msg);
	msg->header.domain_number = dds->domain;
	msg->header.src_port_id = port->port_ds.id;
	msg->header.sequence_id = port->seq_id.pdelay++;
	msg->header.log_msg_interval = port->port_ds.log_min_pdelay_req_interval;
	msg->local_uptime_ms = k_uptime_get();

	net_if_register_timestamp_cb(&port->pdelay_req_ts_cb, NULL, port->iface,
				     port_pdelay_req_timestamp_cb);

	port->pdelay_req_sequence_id = msg->header.sequence_id;
	port->last_pdelay_req_sent = msg;

	ret = port_msg_send(port, msg, PTP_SOCKET_EVENT);
	if (ret < 0) {
		port_pdelay_clear_request_exchange(port);
		return -EFAULT;
	}

	LOG_DBG("Port %d sends Pdelay_Req message", port->port_ds.id.port_number);
	return 0;
}

static int port_sync_msg_transmit(struct ptp_port *port)
{
	const struct ptp_default_ds *dds = ptp_clock_default_ds();
	const struct ptp_time_prop_ds *tpds = ptp_clock_time_prop_ds();
	struct ptp_msg *msg = ptp_msg_alloc();
	int ret;

	if (!msg) {
		return -ENOMEM;
	}

	if (port->sync_fup_pending) {
		LOG_WRN("Port %d missing TX timestamp for previous Sync sequence %u, skipping "
			"Follow_Up",
			port->port_ds.id.port_number, port->sync_fup_sequence_id);
		port->sync_fup_pending = false;
		port->seq_id.sync++;
	}

	msg->header.type_major_sdo_id = PTP_MSG_SYNC;
	msg->header.version	      = PTP_VERSION;
	msg->header.msg_length	      = sizeof(struct ptp_sync_msg);
	msg->header.domain_number     = dds->domain;
	msg->header.flags[0]	      = PTP_MSG_TWO_STEP_FLAG;
	msg->header.flags[1]	      = tpds->flags;
	msg->header.src_port_id	      = port->port_ds.id;
	msg->header.sequence_id	      = port->seq_id.sync;
	msg->header.log_msg_interval  = port->port_ds.log_sync_interval;

	msg->sync.origin_timestamp.seconds_high = 0;
	msg->sync.origin_timestamp.seconds_low = 0;
	msg->sync.origin_timestamp.nanoseconds = 0;

	net_if_register_timestamp_cb(&port->sync_ts_cb,
				     NULL,
				     port->iface,
				     port_sync_timestamp_cb);

	port->sync_fup_pending = true;
	port->sync_fup_sequence_id = msg->header.sequence_id;

	ret = port_msg_send(port, msg, PTP_SOCKET_EVENT);
	ptp_msg_unref(msg);

	if (ret < 0) {
		port->sync_fup_pending = false;
		net_if_unregister_timestamp_cb(&port->sync_ts_cb);
		return -EFAULT;
	}
	LOG_DBG("Port %d sends Sync message", port->port_ds.id.port_number);
	return 0;
}

static void port_timer_init(struct k_timer *timer, k_timer_expiry_t timeout_fn, void *user_data)
{
	k_timer_init(timer, timeout_fn, NULL);
	k_timer_user_data_set(timer, user_data);
}

static void port_timer_to_handler(struct k_timer *timer)
{
	struct ptp_port *port = (struct ptp_port *)k_timer_user_data_get(timer);

	if (timer == &port->timers.announce) {
		atomic_set_bit(&port->timeouts, PTP_PORT_TIMER_ANNOUNCE_TO);
	} else if (timer == &port->timers.sync) {
		atomic_set_bit(&port->timeouts, PTP_PORT_TIMER_SYNC_TO);
	} else if (timer == &port->timers.delay) {
		atomic_set_bit(&port->timeouts, PTP_PORT_TIMER_DELAY_TO);
	} else if (timer == &port->timers.qualification) {
		atomic_set_bit(&port->timeouts, PTP_PORT_TIMER_QUALIFICATION_TO);
	} else if (timer == &port->timers.pdelay) {
		atomic_set_bit(&port->timeouts, PTP_PORT_TIMER_PDELAY_TO);
	}

	ptp_clock_signal_timeout();
}

/* Release the oldest message of a foreign timeTransmitter record. */
static void foreign_clock_msg_drop(struct ptp_foreign_tt_clock *foreign)
{
	struct ptp_msg *msg = (struct ptp_msg *)k_fifo_get(&foreign->messages, K_NO_WAIT);

	ptp_msg_unref(msg);
	foreign->messages_count--;
	foreign_msgs_count--;
}

/* Keep a message in a foreign timeTransmitter record as its newest one. */
static void foreign_clock_msg_add(struct ptp_foreign_tt_clock *foreign, struct ptp_msg *msg)
{
	ptp_msg_ref(msg);
	foreign->messages_count++;
	foreign_msgs_count++;
	k_fifo_put(&foreign->messages, (void *)msg);
}

/* Make sure that one more message can be kept in a foreign timeTransmitter
 * record. When the limit is reached, the oldest message of the record makes
 * room for the new one. The record of the current timeTransmitter may also
 * take the place of a message of another record of the same port.
 */
static bool foreign_clock_msg_reserve(struct ptp_foreign_tt_clock *foreign, bool current_tt)
{
	struct ptp_foreign_tt_clock *other;

	if (foreign_msgs_count < FOREIGN_MSGS_MAX) {
		return true;
	}

	if (foreign->messages_count > 0) {
		foreign_clock_msg_drop(foreign);
		return true;
	}

	if (!current_tt) {
		return false;
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&foreign->port->foreign_list, other, node) {
		if (other != foreign && other->messages_count > 0) {
			foreign_clock_msg_drop(other);
			return true;
		}
	}

	return false;
}

static void foreign_clock_cleanup(struct ptp_foreign_tt_clock *foreign)
{
	struct ptp_msg *msg;
	int64_t age, timeout, current = k_uptime_get();

	while (foreign->messages_count > FOREIGN_TIME_TRANSMITTER_THRESHOLD) {
		foreign_clock_msg_drop(foreign);
	}

	/* Remove messages that don't arrived at
	 * FOREIGN_TIME_TRANSMITTER_TIME_WINDOW (4 * announce interval) - IEEE 1588-2019 9.3.2.4.5
	 */
	while (!k_fifo_is_empty(&foreign->messages)) {
		msg = (struct ptp_msg *)k_fifo_peek_head(&foreign->messages);

		if (msg->header.log_msg_interval <= -31) {
			timeout = 0;
		} else if (msg->header.log_msg_interval >= 31) {
			timeout = INT64_MAX;
		} else if (msg->header.log_msg_interval > 0) {
			timeout = (int64_t)FOREIGN_TIME_TRANSMITTER_TIME_WINDOW_MUL *
				  (1 << msg->header.log_msg_interval) * NSEC_PER_SEC;
		} else {
			timeout = (int64_t)FOREIGN_TIME_TRANSMITTER_TIME_WINDOW_MUL * NSEC_PER_SEC /
				  (1 << (-msg->header.log_msg_interval));
		}

		age = (current - msg->local_uptime_ms) * NSEC_PER_MSEC;

		if (age < timeout) {
			/* Remaining messages are within time window */
			break;
		}

		foreign_clock_msg_drop(foreign);
	}
}

static void port_clear_foreign_clock_records(struct ptp_foreign_tt_clock *foreign)
{
	while (!k_fifo_is_empty(&foreign->messages)) {
		foreign_clock_msg_drop(foreign);
	}
}

static void port_delay_req_cleanup(struct ptp_port *port)
{
	struct ptp_msg *msg;
	int64_t age, current = k_uptime_get();

	while (!sys_slist_is_empty(&port->delay_req_list)) {
		msg = CONTAINER_OF(sys_slist_peek_head(&port->delay_req_list), struct ptp_msg,
				   node);

		age = (current - msg->local_uptime_ms) * NSEC_PER_MSEC;

		if (age < PORT_DELAY_REQ_CLEAR_TO) {
			break;
		}

		(void)sys_slist_get(&port->delay_req_list);
		ptp_msg_unref(msg);
	}
}

static void port_clear_delay_req(struct ptp_port *port)
{
	sys_snode_t *prev = NULL;
	struct ptp_msg *msg;

	SYS_SLIST_FOR_EACH_CONTAINER(&port->delay_req_list, msg, node) {
		ptp_msg_unref(msg);
		sys_slist_remove(&port->delay_req_list, prev, &msg->node);
		prev = &msg->node;
	}
}

static void port_sync_fup_ooo_handle(struct ptp_port *port, struct ptp_msg *msg)
{
	struct ptp_msg *last = port->last_sync_fup;

	if (ptp_msg_type(msg) != PTP_MSG_FOLLOW_UP &&
	    ptp_msg_type(msg) != PTP_MSG_SYNC) {
		return;
	}

	if (!last) {
		port->last_sync_fup = msg;
		ptp_msg_ref(msg);
		return;
	}

	if (ptp_msg_type(last) == PTP_MSG_SYNC &&
	    ptp_msg_type(msg) == PTP_MSG_FOLLOW_UP &&
	    msg->header.sequence_id == last->header.sequence_id) {

		port_synchronize(port,
				 last->timestamp.host,
				 msg->timestamp.protocol,
				 last->header.correction,
				 msg->header.correction,
				 last->rx_timestamp_valid);

		ptp_msg_unref(port->last_sync_fup);
		port->last_sync_fup = NULL;
	} else if (ptp_msg_type(last) == PTP_MSG_FOLLOW_UP &&
		   ptp_msg_type(msg) == PTP_MSG_SYNC &&
		   msg->header.sequence_id == last->header.sequence_id) {

		port_synchronize(port,
				 msg->timestamp.host,
				 last->timestamp.protocol,
				 msg->header.correction,
				 last->header.correction,
				 msg->rx_timestamp_valid);

		ptp_msg_unref(port->last_sync_fup);
		port->last_sync_fup = NULL;
	} else {
		ptp_msg_unref(port->last_sync_fup);
		port->last_sync_fup = msg;
		ptp_msg_ref(msg);
	}
}

static bool port_sync_rx_timestamp_valid(struct ptp_port *port, struct ptp_msg *msg)
{
	if (msg->rx_timestamp_valid && !port_timestamp_is_missing(&msg->timestamp.host)) {
		return true;
	}

	LOG_WRN("Port %d drops Sync without valid RX timestamp",
		port->port_ds.id.port_number);

	if (port->last_sync_fup != NULL &&
	    port->last_sync_fup->header.sequence_id == msg->header.sequence_id) {
		ptp_msg_unref(port->last_sync_fup);
		port->last_sync_fup = NULL;
	}

	return false;
}

static int port_announce_msg_process(struct ptp_port *port, struct ptp_msg *msg)
{
	int ret = 0;
	enum ptp_port_state state = ptp_port_state(port);
	const struct ptp_default_ds *dds = ptp_clock_default_ds();

	if (msg->announce.steps_rm >= dds->max_steps_rm) {
		return ret;
	}

	switch (state) {
	case PTP_PS_INITIALIZING:
		__fallthrough;
	case PTP_PS_DISABLED:
		__fallthrough;
	case PTP_PS_FAULTY:
		break;
	case PTP_PS_LISTENING:
		__fallthrough;
	case PTP_PS_PRE_TIME_TRANSMITTER:
		__fallthrough;
	case PTP_PS_TIME_TRANSMITTER:
		__fallthrough;
	case PTP_PS_GRAND_MASTER:
#if CONFIG_PTP_FOREIGN_TIME_TRANSMITTER_FEATURE
		ret = ptp_port_add_foreign_tt(port, msg);
		break;
#else
		__fallthrough;
#endif
	case PTP_PS_TIME_RECEIVER:
		__fallthrough;
	case PTP_PS_UNCALIBRATED:
		__fallthrough;
	case PTP_PS_PASSIVE:
		ret = ptp_port_update_current_time_transmitter(port, msg);
		break;
	default:
		break;
	}

	if (state == PTP_PS_LISTENING) {
		port_timer_set_timeout_random(&port->timers.announce,
					      port->port_ds.announce_receipt_timeout,
					      1,
					      port->port_ds.log_announce_interval);
	}

	return ret;
}

static void port_sync_msg_process(struct ptp_port *port, struct ptp_msg *msg)
{
	enum ptp_port_state state = ptp_port_state(port);

	if (state != PTP_PS_TIME_RECEIVER && state != PTP_PS_UNCALIBRATED) {
		return;
	}

	if (!ptp_msg_current_parent(msg)) {
		return;
	}

	/* The interval is only specified for multicast Sync messages. For unicast
	 * ones it is not applicable, because it is subject to unicast negotiation,
	 * and the field carries 0x7F (IEEE 1588-2019 Table 42).
	 */
	if ((msg->header.flags[0] & PTP_MSG_UNICAST_FLAG) == 0 &&
	    msg->header.log_msg_interval != DEFAULT_LOG_MSG_INTERVAL) {
		if (IN_RANGE(msg->header.log_msg_interval,
			     PTP_LOG_MSG_INTERVAL_MIN, PTP_LOG_MSG_INTERVAL_MAX)) {
			port->port_ds.log_sync_interval = msg->header.log_msg_interval;
		} else {
			LOG_WRN("Port %d ignoring bogus Sync interval 2^%d",
				port->port_ds.id.port_number, msg->header.log_msg_interval);
		}
	}

	if (!port_sync_rx_timestamp_valid(port, msg)) {
		return;
	}

	msg->header.correction += port->port_ds.delay_asymmetry;

	if (!(msg->header.flags[0] & PTP_MSG_TWO_STEP_FLAG)) {
		port_synchronize(port,
				 msg->timestamp.host,
				 msg->timestamp.protocol,
				 msg->header.correction,
				 0,
				 msg->rx_timestamp_valid);

		if (port->last_sync_fup) {
			ptp_msg_unref(port->last_sync_fup);
			port->last_sync_fup = NULL;
		}

		return;
	}

	port_sync_fup_ooo_handle(port, msg);
}

static void port_follow_up_msg_process(struct ptp_port *port, struct ptp_msg *msg)
{
	enum ptp_port_state state = ptp_port_state(port);

	if (state != PTP_PS_TIME_RECEIVER && state != PTP_PS_UNCALIBRATED) {
		return;
	}

	if (!ptp_msg_current_parent(msg)) {
		return;
	}

	port_sync_fup_ooo_handle(port, msg);
}

static int port_delay_req_msg_process(struct ptp_port *port, struct ptp_msg *msg)
{
	int ret;
	struct ptp_msg *resp;
	enum ptp_port_state state = ptp_port_state(port);
	const struct ptp_default_ds *dds = ptp_clock_default_ds();

	if (port->port_ds.delay_mechanism != PTP_DM_E2E) {
		return 0;
	}

	if (state != PTP_PS_TIME_TRANSMITTER && state != PTP_PS_GRAND_MASTER) {
		return 0;
	}

	if (!msg->rx_timestamp_valid || port_timestamp_is_missing(&msg->timestamp.host)) {
		LOG_WRN("Port %d missing RX timestamp for Delay_Req sequence %u",
			port->port_ds.id.port_number, msg->header.sequence_id);
		return 0;
	}

	resp = ptp_msg_alloc();
	if (!resp) {
		return -ENOMEM;
	}

	resp->header.type_major_sdo_id = PTP_MSG_DELAY_RESP;
	resp->header.version	       = PTP_VERSION;
	resp->header.msg_length	       = sizeof(struct ptp_delay_resp_msg);
	resp->header.domain_number     = dds->domain;
	resp->header.correction	       = msg->header.correction;
	resp->header.src_port_id       = port->port_ds.id;
	resp->header.sequence_id       = msg->header.sequence_id;
	resp->header.log_msg_interval  = port->port_ds.log_min_delay_req_interval;

	resp->delay_resp.receive_timestamp.seconds_high = msg->timestamp.host._sec.high;
	resp->delay_resp.receive_timestamp.seconds_low = msg->timestamp.host._sec.low;
	resp->delay_resp.receive_timestamp.nanoseconds = msg->timestamp.host.nanosecond;
	resp->delay_resp.req_port_id = msg->header.src_port_id;

	if (msg->header.flags[0] & PTP_MSG_UNICAST_FLAG) {
		/* Respond directly to the requesting timeReceiver. */
		resp->header.flags[0] |= PTP_MSG_UNICAST_FLAG;
		resp->header.log_msg_interval = DEFAULT_LOG_MSG_INTERVAL;
		memcpy(&resp->addr, &msg->addr, sizeof(resp->addr));
		ret = port_msg_sendto(port, resp, PTP_SOCKET_EVENT);
	} else {
		ret = port_msg_send(port, resp, PTP_SOCKET_EVENT);
	}
	ptp_msg_unref(resp);

	if (ret < 0) {
		return -EFAULT;
	}

	LOG_DBG("Port %d responds to Delay_Req message", port->port_ds.id.port_number);
	return 0;
}

static void port_delay_resp_msg_process(struct ptp_port *port, struct ptp_msg *msg)
{
	uint64_t t3, t4, t4c;
	sys_snode_t *prev = NULL;
	struct ptp_msg *req;
	enum ptp_port_state state = ptp_port_state(port);

	if (port->port_ds.delay_mechanism != PTP_DM_E2E) {
		return;
	}

	if (state != PTP_PS_TIME_RECEIVER && state != PTP_PS_UNCALIBRATED) {
		return;
	}

	if (!ptp_msg_current_parent(msg)) {
		/* A Delay_Resp of the previous time transmitter, in flight after a
		 * change, would give a delay sample that mixes two paths.
		 */
		return;
	}

	if (!ptp_port_id_eq(&msg->delay_resp.req_port_id, &port->port_ds.id)) {
		/* Message is not meant for this PTP Port */
		return;
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&port->delay_req_list, req, node) {
		if (msg->header.sequence_id == net_ntohs(req->header.sequence_id)) {
			break;
		}
		prev = &req->node;
	}

	if (!req) {
		return;
	}

	t3 = req->timestamp.host.second * NSEC_PER_SEC + req->timestamp.host.nanosecond;
	t4 = msg->timestamp.protocol.second * NSEC_PER_SEC + msg->timestamp.protocol.nanosecond;
	t4c = t4 - (msg->header.correction >> 16);

	ptp_clock_delay(t3, t4c);

	sys_slist_remove(&port->delay_req_list, prev, &req->node);
	ptp_msg_unref(req);

	port_hybrid_delay_resp_received(port);

	if (msg->header.log_msg_interval == DEFAULT_LOG_MSG_INTERVAL) {
		/* 0x7F means the interval is not applicable, because it is subject
		 * to unicast negotiation (IEEE 1588-2019 Table 42). A
		 * timeTransmitter answering unicast Delay_Req messages may instead
		 * advertise its preferred interval (RFC 9760, section 7.2), so the
		 * field is evaluated for unicast Delay_Resp messages as well.
		 */
		return;
	}

	if (msg->header.log_msg_interval < PTP_LOG_MSG_INTERVAL_MIN ||
	    msg->header.log_msg_interval > PTP_LOG_MSG_INTERVAL_MAX) {
		LOG_WRN("Port %d ignoring bogus Delay_Req interval 2^%d",
			port->port_ds.id.port_number, msg->header.log_msg_interval);
		return;
	}

	port->port_ds.log_min_delay_req_interval = msg->header.log_msg_interval;
}

static int port_pdelay_req_msg_process(struct ptp_port *port, struct ptp_msg *msg)
{
	const struct ptp_default_ds *dds = ptp_clock_default_ds();
	struct ptp_msg *resp;
	int ret;

	if (!port_pdelay_active(port)) {
		return 0;
	}

	if (!msg->rx_timestamp_valid || port_timestamp_is_missing(&msg->timestamp.host)) {
		LOG_WRN("Port %d drops Pdelay_Req without valid RX timestamp",
			port->port_ds.id.port_number);
		return 0;
	}

	port_pdelay_clear_response_exchange(port);

	resp = ptp_msg_alloc();
	if (resp == NULL) {
		return -ENOMEM;
	}

	resp->header.type_major_sdo_id = PTP_MSG_PDELAY_RESP;
	resp->header.version = PTP_VERSION;
	resp->header.msg_length = sizeof(struct ptp_pdelay_resp_msg);
	resp->header.domain_number = dds->domain;
	resp->header.flags[0] = PTP_MSG_TWO_STEP_FLAG;
	resp->header.correction = msg->header.correction;
	resp->header.src_port_id = port->port_ds.id;
	resp->header.sequence_id = msg->header.sequence_id;
	resp->header.log_msg_interval = port->port_ds.log_min_pdelay_req_interval;

	resp->pdelay_resp.req_receipt_timestamp.seconds_high = msg->timestamp.host._sec.high;
	resp->pdelay_resp.req_receipt_timestamp.seconds_low = msg->timestamp.host._sec.low;
	resp->pdelay_resp.req_receipt_timestamp.nanoseconds = msg->timestamp.host.nanosecond;
	resp->pdelay_resp.req_port_id = msg->header.src_port_id;

	net_if_register_timestamp_cb(&port->pdelay_resp_ts_cb, NULL, port->iface,
				     port_pdelay_resp_timestamp_cb);

	port->last_pdelay_req_received = msg;
	ptp_msg_ref(msg);

	ret = port_msg_send(port, resp, PTP_SOCKET_EVENT);
	ptp_msg_unref(resp);

	if (ret < 0) {
		port_pdelay_clear_response_exchange(port);
		return -EFAULT;
	}

	LOG_DBG("Port %d responds to Pdelay_Req message", port->port_ds.id.port_number);
	return 0;
}

static bool port_pdelay_msg_matches_request(struct ptp_port *port, struct ptp_msg *msg,
					    const struct ptp_port_id *req_port_id)
{
	if (!port_pdelay_active(port) || port->last_pdelay_req_sent == NULL) {
		return false;
	}

	if (msg->header.sequence_id != port->pdelay_req_sequence_id) {
		LOG_DBG("Port %d ignores stale Pdelay message sequence %u (pending %u)",
			port->port_ds.id.port_number, msg->header.sequence_id,
			port->pdelay_req_sequence_id);
		return false;
	}

	if (!ptp_port_id_eq(req_port_id, &port->port_ds.id)) {
		LOG_DBG("Port %d ignores Pdelay message not addressed to local request",
			port->port_ds.id.port_number);
		return false;
	}

	return true;
}

static void port_pdelay_resp_msg_process(struct ptp_port *port, struct ptp_msg *msg)
{
	if (!port_pdelay_msg_matches_request(port, msg, &msg->pdelay_resp.req_port_id)) {
		return;
	}

	if ((msg->header.flags[0] & PTP_MSG_TWO_STEP_FLAG) == 0U) {
		LOG_WRN("Port %d rejects one-step Pdelay_Resp sequence %u",
			port->port_ds.id.port_number, msg->header.sequence_id);
		port_pdelay_clear_request_exchange(port);
		return;
	}

	if (!msg->rx_timestamp_valid || port_timestamp_is_missing(&msg->timestamp.host)) {
		LOG_WRN("Port %d drops Pdelay_Resp without valid RX timestamp",
			port->port_ds.id.port_number);
		port_pdelay_clear_request_exchange(port);
		return;
	}

	if (port->last_pdelay_resp != NULL) {
		if (!ptp_port_id_eq(&port->last_pdelay_resp->header.src_port_id,
				    &msg->header.src_port_id)) {
			LOG_WRN("Port %d detected multiple Pdelay responders for sequence %u",
				port->port_ds.id.port_number, msg->header.sequence_id);
			port_pdelay_clear_request_exchange(port);
			return;
		}

		ptp_msg_unref(port->last_pdelay_resp);
	}

	port->last_pdelay_resp = msg;
	ptp_msg_ref(msg);

	port_pdelay_try_complete(port);
}

static void port_pdelay_resp_follow_up_msg_process(struct ptp_port *port, struct ptp_msg *msg)
{
	if (!port_pdelay_msg_matches_request(port, msg, &msg->pdelay_resp_follow_up.req_port_id)) {
		return;
	}

	if (port->last_pdelay_resp_fup != NULL &&
	    !ptp_port_id_eq(&port->last_pdelay_resp_fup->header.src_port_id,
			    &msg->header.src_port_id)) {
		ptp_msg_unref(port->last_pdelay_resp_fup);
		port->last_pdelay_resp_fup = NULL;
	}

	if (port->last_pdelay_resp_fup != NULL) {
		ptp_msg_unref(port->last_pdelay_resp_fup);
	}

	port->last_pdelay_resp_fup = msg;
	ptp_msg_ref(msg);

	port_pdelay_try_complete(port);
}

static struct ptp_msg *port_management_resp_prepare(struct ptp_port *port, struct ptp_msg *req)
{
	struct ptp_msg *resp = ptp_msg_alloc();
	const struct ptp_default_ds *dds = ptp_clock_default_ds();

	if (!resp) {
		return NULL;
	}

	resp->header.type_major_sdo_id = PTP_MSG_MANAGEMENT;
	resp->header.version	       = PTP_VERSION;
	resp->header.msg_length	       = sizeof(struct ptp_management_msg);
	resp->header.domain_number     = dds->domain;
	resp->header.src_port_id       = port->port_ds.id;
	resp->header.sequence_id       = req->header.sequence_id;
	resp->header.log_msg_interval  = port->port_ds.log_min_delay_req_interval;

	if (req->management.action == PTP_MGMT_GET ||
	    req->management.action == PTP_MGMT_SET) {
		resp->management.action = PTP_MGMT_RESP;
	} else if (req->management.action == PTP_MGMT_CMD) {
		resp->management.action = PTP_MGMT_ACK;
	}

	memcpy(&resp->management.target_port_id,
	       &req->header.src_port_id,
	       sizeof(struct ptp_port_id));

	resp->management.starting_boundary_hops = req->management.starting_boundary_hops -
						 req->management.boundary_hops;
	resp->management.boundary_hops = resp->management.starting_boundary_hops;

	return resp;
}

static int port_management_resp_tlv_fill(struct ptp_port *port,
					 struct ptp_msg *req,
					 struct ptp_msg *resp,
					 struct ptp_tlv_mgmt *req_mgmt)
{
	int length = 0;
	struct ptp_tlv_mgmt *mgmt;
	struct ptp_tlv_default_ds *tlv_dds;
	struct ptp_tlv_parent_ds *tlv_pds;
	const struct ptp_parent_ds *pds = ptp_clock_parent_ds();
	const struct ptp_current_ds *cds = ptp_clock_current_ds();
	const struct ptp_default_ds *dds = ptp_clock_default_ds();
	const struct ptp_time_prop_ds *tpds = ptp_clock_time_prop_ds();
	struct ptp_tlv_container *container  = ptp_tlv_alloc();

	if (!container) {
		return -ENOMEM;
	}

	container->tlv = (struct ptp_tlv *)resp->management.suffix;
	mgmt = (struct ptp_tlv_mgmt *)container->tlv;
	mgmt->type = PTP_TLV_TYPE_MANAGEMENT;
	mgmt->id = req_mgmt->id;

	switch (mgmt->id) {
	case PTP_MGMT_DEFAULT_DATA_SET:
		tlv_dds = (struct ptp_tlv_default_ds *)mgmt->data;

		length = sizeof(struct ptp_tlv_default_ds);
		tlv_dds->flags = 0x1 | (dds->time_receiver_only << 1);
		tlv_dds->n_ports = dds->n_ports;
		tlv_dds->priority1 = dds->priority1;
		tlv_dds->priority2 = dds->priority2;
		tlv_dds->domain = dds->domain;
		memcpy(&tlv_dds->clk_id, &dds->clk_id, sizeof(tlv_dds->clk_id));
		memcpy(&tlv_dds->clk_quality, &dds->clk_quality, sizeof(tlv_dds->clk_quality));
		break;
	case PTP_MGMT_CURRENT_DATA_SET:
		length = sizeof(struct ptp_tlv_current_ds);
		memcpy(mgmt->data, cds, sizeof(struct ptp_tlv_current_ds));
		break;
	case PTP_MGMT_PARENT_DATA_SET:
		tlv_pds = (struct ptp_tlv_parent_ds *)mgmt->data;

		length = sizeof(struct ptp_tlv_parent_ds);

		tlv_pds->obsreved_parent_offset_scaled_log_variance =
			pds->obsreved_parent_offset_scaled_log_variance;
		tlv_pds->obsreved_parent_clk_phase_change_rate =
			pds->obsreved_parent_clk_phase_change_rate;
		tlv_pds->gm_priority1 = pds->gm_priority1;
		tlv_pds->gm_priority2 = pds->gm_priority2;
		memcpy(&tlv_pds->port_id, &pds->port_id, sizeof(tlv_pds->port_id));
		memcpy(&tlv_pds->gm_id, &pds->gm_id, sizeof(tlv_pds->gm_id));
		memcpy(&tlv_pds->gm_clk_quality,
		       &pds->gm_clk_quality,
		       sizeof(tlv_pds->gm_clk_quality));

		break;
	case PTP_MGMT_TIME_PROPERTIES_DATA_SET:
		length = sizeof(struct ptp_tlv_time_prop_ds);
		memcpy(mgmt->data, tpds, sizeof(struct ptp_tlv_time_prop_ds));
		break;
	case PTP_MGMT_PORT_DATA_SET:
		length = sizeof(struct ptp_tlv_port_ds);
		memcpy(mgmt->data, &port->port_ds, sizeof(struct ptp_tlv_port_ds));
		break;
	case PTP_MGMT_PRIORITY1:
		length = sizeof(dds->priority1);
		*mgmt->data = dds->priority1;
		break;
	case PTP_MGMT_PRIORITY2:
		length = sizeof(dds->priority2);
		*mgmt->data = dds->priority2;
		break;
	case PTP_MGMT_DOMAIN:
		length = sizeof(dds->domain);
		*mgmt->data = dds->domain;
		break;
	case PTP_MGMT_TIME_RECEIVER_ONLY:
		length = sizeof(dds->time_receiver_only);
		*mgmt->data = dds->time_receiver_only;
		break;
	case PTP_MGMT_LOG_ANNOUNCE_INTERVAL:
		length = sizeof(port->port_ds.log_announce_interval);
		*mgmt->data = port->port_ds.log_announce_interval;
		break;
	case PTP_MGMT_LOG_SYNC_INTERVAL:
		length = sizeof(port->port_ds.log_sync_interval);
		*mgmt->data = port->port_ds.log_sync_interval;
		break;
	case PTP_MGMT_VERSION_NUMBER:
		length = sizeof(port->port_ds.version);
		*mgmt->data = port->port_ds.version;
		break;
	case PTP_MGMT_CLOCK_ACCURACY:
		length = sizeof(dds->clk_quality.accuracy);
		*mgmt->data = dds->clk_quality.accuracy;
		break;
	case PTP_MGMT_DELAY_MECHANISM:
		length = sizeof(uint8_t);
		*mgmt->data = port->port_ds.delay_mechanism;
		break;
	case PTP_MGMT_LOG_MIN_PDELAY_REQ_INTERVAL:
		length = sizeof(port->port_ds.log_min_pdelay_req_interval);
		*mgmt->data = port->port_ds.log_min_pdelay_req_interval;
		break;
	default:
		ptp_tlv_free(container);
		return -EINVAL;
	}

	/* Management TLV length shall be an even number */
	if (length % 2) {
		mgmt->data[length] = 0;
		length++;
	}

	container->tlv->length = sizeof(mgmt->id) + length;
	resp->header.msg_length += sizeof(*container->tlv) + container->tlv->length;
	sys_slist_append(&resp->tlvs, &container->node);

	return 0;
}

static bool port_management_tlv_has_data(struct ptp_tlv_mgmt *tlv, size_t length)
{
	return tlv->length >= sizeof(tlv->id) + length;
}

static int port_management_set(struct ptp_port *port,
			       struct ptp_msg *req,
			       struct ptp_tlv_mgmt *tlv)
{
	static const int8_t limit = sizeof(uint64_t) * CHAR_BIT - 1;
	bool send_resp = false;
	int8_t value;

	switch (tlv->id) {
	case PTP_MGMT_LOG_ANNOUNCE_INTERVAL:
		if (!port_management_tlv_has_data(tlv, sizeof(uint8_t))) {
			return ptp_port_management_error(port, req, PTP_MGMT_ERR_WRONG_LENGTH);
		}
		/* Use limits to protect from undefined bitwise shift operations */
		port->port_ds.log_announce_interval = CLAMP((int8_t)*tlv->data, -limit, limit);
		send_resp = true;
		break;
	case PTP_MGMT_LOG_SYNC_INTERVAL:
		if (!port_management_tlv_has_data(tlv, sizeof(uint8_t))) {
			return ptp_port_management_error(port, req, PTP_MGMT_ERR_WRONG_LENGTH);
		}
		/* Use limits to protect from undefined bitwise shift operations */
		port->port_ds.log_sync_interval = CLAMP((int8_t)*tlv->data, -limit, limit);
		send_resp = true;
		break;
	case PTP_MGMT_DELAY_MECHANISM:
		return ptp_port_management_error(port, req, PTP_MGMT_ERR_NOT_SUPPORTED);
	case PTP_MGMT_LOG_MIN_PDELAY_REQ_INTERVAL:
		if (!port_management_tlv_has_data(tlv, sizeof(uint8_t))) {
			return ptp_port_management_error(port, req, PTP_MGMT_ERR_WRONG_LENGTH);
		}
		value = (int8_t)*tlv->data;
		if (value < PTP_LOG_MIN_PDELAY_REQ_INTERVAL_MIN ||
		    value > PTP_LOG_MIN_PDELAY_REQ_INTERVAL_MAX) {
			return ptp_port_management_error(port, req, PTP_MGMT_ERR_WRONG_VALUE);
		}
		port->port_ds.log_min_pdelay_req_interval = value;
		if (port_pdelay_active(port)) {
			k_timer_stop(&port->timers.pdelay);
			atomic_clear_bit(&port->timeouts, PTP_PORT_TIMER_PDELAY_TO);
			port_pdelay_schedule(port);
		}
		send_resp = true;
		break;
	case PTP_MGMT_UNICAST_NEGOTIATION_ENABLE:
		/* TODO unicast */
		break;
	default:
		break;
	}

	return send_resp ? ptp_port_management_resp(port, req, tlv) : 0;
}

static int port_enable(struct ptp_port *port)
{
	while (!net_if_is_up(port->iface)) {
		return -1;
	}

	port->link_status = PORT_LINK_UP;
	port->l2_try_recvmsg = true;
	port->l2_recvmsg_fallback_warned = false;
	port->l2_recvmsg_retry_at = 0;

	if (ptp_transport_open(port)) {
		LOG_ERR("Couldn't open socket on Port %d.", port->port_ds.id.port_number);
		return -1;
	}

	port->port_ds.enable = true;

	ptp_clock_pollfd_invalidate();
	LOG_DBG("Port %d opened", port->port_ds.id.port_number);
	return 0;
}

static bool port_is_enabled(struct ptp_port *port)
{
	enum ptp_port_state state = ptp_port_state(port);

	if (state == PTP_PS_FAULTY ||
	    state == PTP_PS_DISABLED ||
	    state == PTP_PS_INITIALIZING) {
		return false;
	}
	return true;
}

static void port_disable(struct ptp_port *port)
{
	k_timer_stop(&port->timers.announce);
	k_timer_stop(&port->timers.delay);
	k_timer_stop(&port->timers.sync);
	k_timer_stop(&port->timers.qualification);
	k_timer_stop(&port->timers.pdelay);

	atomic_clear(&port->timeouts);

	ptp_transport_close(port);
	ptp_port_free_foreign_tts(port);
	port->best = NULL;

	if (port->last_sync_fup) {
		ptp_msg_unref(port->last_sync_fup);
		port->last_sync_fup = NULL;
	}

	port_clear_delay_req(port);
	port_pdelay_clear_exchange(port);
	port_pdelay_reset_measurement(port);
	port_hybrid_tt_addr_invalidate(port);

	net_if_unregister_timestamp_cb(&port->sync_ts_cb);
	net_if_unregister_timestamp_cb(&port->delay_req_ts_cb);

	ptp_clock_pollfd_invalidate();
	port->sync_fup_pending = false;
	port->sync_fup_sequence_id = 0;
	port->pdelay_req_sequence_id = 0;
	port->port_ds.enable = false;
	LOG_DBG("Port %d disabled", port->port_ds.id.port_number);
}

int port_state_update(struct ptp_port *port, enum ptp_port_event event, bool tt_diff)
{
	enum ptp_port_state next_state = port->state_machine(ptp_port_state(port),
							     event,
							     tt_diff);

	if (next_state == PTP_PS_FAULTY) {
		/* clear fault if interface is UP */
		if (net_if_oper_state(port->iface) == NET_IF_OPER_UP) {
			next_state = port->state_machine(next_state, PTP_EVT_FAULT_CLEARED, false);
		}
	}

	if (next_state == PTP_PS_INITIALIZING) {
		if (port_is_enabled(port)) {
			port_disable(port);
		}
		if (port_enable(port)) {
			event = PTP_EVT_FAULT_DETECTED;
		} else {
			event = PTP_EVT_INIT_COMPLETE;
		}
		next_state = port->state_machine(next_state, event, false);
	}

	if (next_state != ptp_port_state(port)) {
		LOG_DBG("Port %d changed state from %s to %s",
			port->port_ds.id.port_number,
			port_state_str(ptp_port_state(port)),
			port_state_str(next_state));

		port->port_ds.state = next_state;
		return 1;
	}

	return 0;
}

/* In the test, only part of the subsystem is included, exclude this. */
#ifdef CONFIG_PTP
static void port_link_monitor(uint64_t mgmt_event, struct net_if *iface, void *info __unused,
			      size_t info_length __unused, void *user_data __unused)
{
	enum ptp_port_event event = PTP_EVT_NONE;
	struct ptp_port *port;
	uint8_t iface_state = mgmt_event == NET_EVENT_IF_UP ? PORT_LINK_UP : PORT_LINK_DOWN;

	if ((mgmt_event != NET_EVENT_IF_UP) && (mgmt_event != NET_EVENT_IF_DOWN)) {
		return;
	}

	port = ptp_clock_port_from_iface(iface);

	if (port == NULL) {
		return;
	}

	if (iface_state & port->link_status) {
		port->link_status = iface_state;
	} else {
		port->link_status = iface_state | PORT_LINK_CHANGED;
		LOG_DBG("Port %d link %s",
			port->port_ds.id.port_number,
			port->link_status & PORT_LINK_UP ? "up" : "down");
	}

	if (port->link_status & PORT_LINK_CHANGED) {
		event = iface_state == PORT_LINK_UP ?
			PTP_EVT_FAULT_CLEARED : PTP_EVT_FAULT_DETECTED;
		port->link_status ^= PORT_LINK_CHANGED;
	}

	if (port->link_status & PORT_LINK_DOWN) {
		ptp_clock_state_decision_req();
	}

	ptp_port_event_handle(port, event, false);
}

NET_MGMT_REGISTER_EVENT_HANDLER(ptp_iface_events, PORT_LINK_EVENT_MASK, port_link_monitor, NULL);
#endif /* CONFIG_PTP */

void ptp_port_init(struct net_if *iface, void *user_data)
{
	struct ptp_port *port;
	const struct ptp_default_ds *dds = ptp_clock_default_ds();

	ARG_UNUSED(user_data);

	if (net_if_l2(iface) != &NET_L2_GET_NAME(ETHERNET)) {
		return;
	}

	if (dds->n_ports >= CONFIG_PTP_NUM_PORTS) {
		LOG_WRN("Exceeded number of PTP Ports.");
		return;
	}

	port = &ports[dds->n_ports];

	port->iface = iface;
	port->best = NULL;
	port->socket[PTP_SOCKET_EVENT] = -1;
	port->socket[PTP_SOCKET_GENERAL] = -1;

	port->state_machine = dds->time_receiver_only ? ptp_tr_state_machine : ptp_state_machine;
	port->last_sync_fup = NULL;
	port->sync_fup_pending = false;
	port->sync_fup_sequence_id = 0;
	port->l2_try_recvmsg = true;
	port->l2_recvmsg_fallback_warned = false;
	port->l2_recvmsg_retry_at = 0;
	port->last_pdelay_req_sent = NULL;
	port->last_pdelay_req_received = NULL;
	port->last_pdelay_resp = NULL;
	port->last_pdelay_resp_fup = NULL;
	port->pdelay_req_sequence_id = 0;
	port->mean_link_delay_valid = false;
	port->neighbor_rate_ratio = 1.0;
	port->neighbor_rate_ratio_valid = false;
	port->pdelay_prev_resp_origin_ns = 0;
	port->pdelay_prev_resp_ingress_ns = 0;
	port->pdelay_prev_rate_sample_valid = false;
	port_hybrid_tt_addr_invalidate(port);

	port_ds_init(port);
	sys_slist_init(&port->foreign_list);
	sys_slist_init(&port->delay_req_list);

	port_timer_init(&port->timers.delay, port_timer_to_handler, port);
	port_timer_init(&port->timers.announce, port_timer_to_handler, port);
	port_timer_init(&port->timers.sync, port_timer_to_handler, port);
	port_timer_init(&port->timers.qualification, port_timer_to_handler, port);
	port_timer_init(&port->timers.pdelay, port_timer_to_handler, port);

	ptp_clock_pollfd_invalidate();
	ptp_clock_port_add(port);

	LOG_DBG("Port %d initialized", port->port_ds.id.port_number);
}

enum ptp_port_event ptp_port_event_gen(struct ptp_port *port, int idx)
{
	enum ptp_port_event event = PTP_EVT_NONE;
	struct ptp_msg *msg;
	int ret, cnt;

	if (idx < 0) {
		return event;
	}

	msg = ptp_msg_alloc();
	if (!msg) {
		return PTP_EVT_FAULT_DETECTED;
	}

	cnt = ptp_transport_recv(port, msg, idx);
	if (cnt < 0) {
		LOG_ERR("Error during message reception");
		ptp_msg_unref(msg);
		return PTP_EVT_FAULT_DETECTED;
	}

	if (cnt == 0) {
		/* Nothing to process, e.g. an empty datagram */
		ptp_msg_unref(msg);
		return PTP_EVT_NONE;
	}

	/* Anyone on the multicast group can send an unsupported or malformed
	 * message, so it is discarded and does not fault the port.
	 */
	ret = ptp_msg_post_recv(port, msg, cnt);
	if (ret != 0) {
		ptp_msg_unref(msg);
		return PTP_EVT_NONE;
	}

	if ((msg->header.domain_number != ptp_clock_default_ds()->domain) ||
	    ptp_port_id_eq(&msg->header.src_port_id, &port->port_ds.id)) {
		ptp_msg_unref(msg);
		return PTP_EVT_NONE;
	}

	switch (ptp_msg_type(msg)) {
	case PTP_MSG_SYNC:
		port_sync_msg_process(port, msg);
		break;
	case PTP_MSG_DELAY_REQ:
		if (port_delay_req_msg_process(port, msg)) {
			event = PTP_EVT_FAULT_DETECTED;
		}
		break;
	case PTP_MSG_PDELAY_REQ:
		if (port_pdelay_req_msg_process(port, msg) != 0) {
			event = PTP_EVT_FAULT_DETECTED;
		}
		break;
	case PTP_MSG_PDELAY_RESP:
		port_pdelay_resp_msg_process(port, msg);
		break;
	case PTP_MSG_PDELAY_RESP_FOLLOW_UP:
		port_pdelay_resp_follow_up_msg_process(port, msg);
		break;
	case PTP_MSG_FOLLOW_UP:
		port_follow_up_msg_process(port, msg);
		break;
	case PTP_MSG_DELAY_RESP:
		port_delay_resp_msg_process(port, msg);
		break;
	case PTP_MSG_ANNOUNCE:
		if (port_announce_msg_process(port, msg)) {
			event = PTP_EVT_STATE_DECISION;
		}
		break;
	case PTP_MSG_SIGNALING:
		/* Signalling messages not supported */
		break;
	case PTP_MSG_MANAGEMENT:
		if (ptp_clock_management_msg_process(port, msg)) {
			event = PTP_EVT_STATE_DECISION;
		}
		break;
	default:
		break;
	}

	ptp_msg_unref(msg);
	return event;
}

/**
 * @brief Forget the time receiver state that can belong to another time transmitter.
 *
 * A cached Sync or Follow_Up of the previous time transmitter could pair with
 * a message of the new one that has the same sequence ID. In hybrid mode,
 * unicast Delay_Req messages must go to the selected time transmitter.
 * Pending Delay_Req messages stay: a Delay_Resp is accepted only from the
 * parent.
 *
 * @param port Port that becomes a time receiver, or whose selected time
 *             transmitter changed while it stays a time receiver.
 */
static void port_time_receiver_restart(struct ptp_port *port)
{
	if (port->last_sync_fup != NULL) {
		ptp_msg_unref(port->last_sync_fup);
		port->last_sync_fup = NULL;
	}

	port_hybrid_tt_addr_from_best(port);
}

void ptp_port_event_handle(struct ptp_port *port, enum ptp_port_event event, bool tt_diff)
{
	const struct ptp_current_ds *cds = ptp_clock_current_ds();

	if (event == PTP_EVT_NONE) {
		return;
	}

	if (tt_diff) {
		/*
		 * The Sync interval learned so far belongs to the previous time
		 * transmitter; the new one may send unicast Sync messages, which do
		 * not advertise it.
		 */
		port->port_ds.log_sync_interval = CONFIG_PTP_SYNC_LOG_INTERVAL;
		/* The Delay_Req interval learned so far also belongs to the previous
		 * time transmitter. The clock has no mean delay for the new path, so
		 * the first Delay_Req does not wait for the rest of the old interval.
		 */
		port->port_ds.log_min_delay_req_interval = CONFIG_PTP_MIN_DELAY_REQ_LOG_INTERVAL;
		if (port->port_ds.delay_mechanism == PTP_DM_E2E) {
			port_timer_set_timeout_random(&port->timers.delay, 0, 2,
						      port->port_ds.log_min_delay_req_interval);
		}
		/* The port can stay a time receiver, with no state change below */
		port_time_receiver_restart(port);
	}

	if (!port_state_update(port, event, tt_diff)) {
		/* No PTP Port state change */
		return;
	}

	k_timer_stop(&port->timers.announce);
	k_timer_stop(&port->timers.delay);
	k_timer_stop(&port->timers.sync);
	k_timer_stop(&port->timers.qualification);

	switch (port->port_ds.state) {
	case PTP_PS_INITIALIZING:
		break;
	case PTP_PS_FAULTY:
		__fallthrough;
	case PTP_PS_DISABLED:
		port_disable(port);
		break;
	case PTP_PS_LISTENING:
		port_timer_set_timeout_random(&port->timers.announce,
					      port->port_ds.announce_receipt_timeout,
					      1,
					      port->port_ds.log_announce_interval);
		break;
	case PTP_PS_PRE_TIME_TRANSMITTER:
		port_timer_set_timeout(&port->timers.qualification,
				       1 + cds->steps_rm,
				       port->port_ds.log_announce_interval);
		break;
	case PTP_PS_GRAND_MASTER:
		__fallthrough;
	case PTP_PS_TIME_TRANSMITTER:
		port_timer_set_timeout(&port->timers.announce,
				       1,
				       port->port_ds.log_announce_interval);
		port_timer_set_timeout(&port->timers.sync, 1, port->port_ds.log_sync_interval);
		break;
	case PTP_PS_PASSIVE:
		port_timer_set_timeout_random(&port->timers.announce,
					      port->port_ds.announce_receipt_timeout,
					      1,
					      port->port_ds.log_announce_interval);
		break;
	case PTP_PS_UNCALIBRATED:
		if (port->last_sync_fup) {
			ptp_msg_unref(port->last_sync_fup);
			port->last_sync_fup = NULL;
		}
		port_clear_delay_req(port);
		port_pdelay_clear_exchange(port);
		port_hybrid_tt_addr_invalidate(port);
		__fallthrough;
	case PTP_PS_TIME_RECEIVER:
		/* The port was not a time receiver: its cache can be from an earlier time */
		port_time_receiver_restart(port);
		port_timer_set_timeout_random(&port->timers.announce,
					      port->port_ds.announce_receipt_timeout,
					      1,
					      port->port_ds.log_announce_interval);
		if (port->port_ds.delay_mechanism == PTP_DM_E2E) {
			port_timer_set_timeout_random(&port->timers.delay, 0, 2,
						      port->port_ds.log_min_delay_req_interval);
		}
		break;
	};

	port_pdelay_schedule(port);
}

enum ptp_port_state ptp_port_state(struct ptp_port *port)
{
	return (enum ptp_port_state)port->port_ds.state;
}

enum ptp_port_event ptp_port_timer_event_gen(struct ptp_port *port, struct k_timer *timer)
{
	enum ptp_port_event event = PTP_EVT_NONE;
	enum ptp_port_state state = ptp_port_state(port);

	if (timer == &port->timers.pdelay &&
	    atomic_test_bit(&port->timeouts, PTP_PORT_TIMER_PDELAY_TO)) {
		atomic_clear_bit(&port->timeouts, PTP_PORT_TIMER_PDELAY_TO);

		if (!port_pdelay_active(port)) {
			return PTP_EVT_NONE;
		}

		LOG_DBG("Port %d Pdelay_Req timeout", port->port_ds.id.port_number);
		port_pdelay_clear_request_exchange(port);
		port_pdelay_schedule(port);

		return port_pdelay_req_msg_transmit(port) == 0 ? PTP_EVT_NONE
							       : PTP_EVT_FAULT_DETECTED;
	}

	switch (state) {
	case PTP_PS_PRE_TIME_TRANSMITTER:
		if (timer == &port->timers.qualification &&
		    atomic_test_bit(&port->timeouts, PTP_PORT_TIMER_QUALIFICATION_TO)) {
			LOG_DBG("Port %d Qualification timeout", port->port_ds.id.port_number);
			atomic_clear_bit(&port->timeouts, PTP_PORT_TIMER_QUALIFICATION_TO);

			return PTP_EVT_QUALIFICATION_TIMEOUT_EXPIRES;
		}
		break;
	case PTP_PS_GRAND_MASTER:
		__fallthrough;
	case PTP_PS_TIME_TRANSMITTER:
		if (timer == &port->timers.sync &&
		    atomic_test_bit(&port->timeouts, PTP_PORT_TIMER_SYNC_TO)) {
			LOG_DBG("Port %d TX Sync timeout", port->port_ds.id.port_number);
			port_timer_set_timeout(&port->timers.sync,
					       1,
					       port->port_ds.log_sync_interval);
			atomic_clear_bit(&port->timeouts, PTP_PORT_TIMER_SYNC_TO);

			return port_sync_msg_transmit(port) == 0 ? PTP_EVT_NONE :
								   PTP_EVT_FAULT_DETECTED;
		}

		if (timer == &port->timers.announce &&
		    atomic_test_bit(&port->timeouts, PTP_PORT_TIMER_ANNOUNCE_TO)) {
			LOG_DBG("Port %d TimeTransmitter Announce timeout",
				port->port_ds.id.port_number);
			port_timer_set_timeout(&port->timers.announce,
					       1,
					       port->port_ds.log_announce_interval);
			atomic_clear_bit(&port->timeouts, PTP_PORT_TIMER_ANNOUNCE_TO);

			return port_announce_msg_transmit(port) == 0 ? PTP_EVT_NONE :
								       PTP_EVT_FAULT_DETECTED;
		}
		break;
	case PTP_PS_TIME_RECEIVER:
		if (port->port_ds.delay_mechanism == PTP_DM_E2E && timer == &port->timers.delay &&
		    atomic_test_bit(&port->timeouts, PTP_PORT_TIMER_DELAY_TO)) {

			atomic_clear_bit(&port->timeouts, PTP_PORT_TIMER_DELAY_TO);
			port_delay_req_cleanup(port);
			port_timer_set_timeout(&port->timers.delay, 1,
					       port->port_ds.log_min_delay_req_interval);

			if (port_delay_req_msg_transmit(port) < 0) {
				return PTP_EVT_FAULT_DETECTED;
			}
		}
		__fallthrough;
	case PTP_PS_PASSIVE:
		__fallthrough;
	case PTP_PS_UNCALIBRATED:
		__fallthrough;
	case PTP_PS_LISTENING:
		if ((timer == &port->timers.announce || timer == &port->timers.sync) &&
		    (atomic_test_bit(&port->timeouts, PTP_PORT_TIMER_ANNOUNCE_TO) ||
		     atomic_test_bit(&port->timeouts, PTP_PORT_TIMER_SYNC_TO))) {

			LOG_DBG("Port %d %s timeout",
				port->port_ds.id.port_number,
				timer == &port->timers.announce ? "Announce" : "RX Sync");

			atomic_clear_bit(&port->timeouts, PTP_PORT_TIMER_ANNOUNCE_TO);
			atomic_clear_bit(&port->timeouts, PTP_PORT_TIMER_SYNC_TO);

			if (port->best) {
				port_clear_foreign_clock_records(port->best);
			}

			port_delay_req_cleanup(port);
			port_pdelay_clear_request_exchange(port);
			port_hybrid_tt_addr_invalidate(port);
			port_timer_set_timeout_random(&port->timers.announce,
						      port->port_ds.announce_receipt_timeout,
						      1,
						      port->port_ds.log_announce_interval);

			return PTP_EVT_ANNOUNCE_RECEIPT_TIMEOUT_EXPIRES;
		}
		break;
	default:
		break;
	}

	return event;
}

bool ptp_port_id_eq(const struct ptp_port_id *p1, const struct ptp_port_id *p2)
{
	return memcmp(&p1->clk_id, &p2->clk_id, sizeof(p1->clk_id)) == 0 &&
	       p1->port_number == p2->port_number;
}

struct ptp_dataset *ptp_port_best_foreign_ds(struct ptp_port *port)
{
	return port->best ? &port->best->dataset : NULL;
}

struct ptp_foreign_tt_clock *ptp_port_best_foreign(struct ptp_port *port)
{
	struct ptp_foreign_tt_clock *foreign;
	struct ptp_announce_msg *last;

	port->best = NULL;

	if (port->port_ds.time_transmitter_only) {
		return NULL;
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&port->foreign_list, foreign, node) {
		if (!foreign->messages_count) {
			continue;
		}

		foreign_clock_cleanup(foreign);

		if (foreign->messages_count < FOREIGN_TIME_TRANSMITTER_THRESHOLD) {
			continue;
		}

		last = (struct ptp_announce_msg *)k_fifo_peek_tail(&foreign->messages);

		foreign->dataset.priority1 = last->gm_priority1;
		foreign->dataset.priority2 = last->gm_priority2;
		foreign->dataset.steps_rm = last->steps_rm;

		memcpy(&foreign->dataset.clk_quality,
		       &last->gm_clk_quality,
		       sizeof(last->gm_clk_quality));
		memcpy(&foreign->dataset.clk_id, &last->gm_id, sizeof(last->gm_id));
		memcpy(&foreign->dataset.receiver, &port->port_ds.id, sizeof(port->port_ds.id));

		if (!port->best) {
			port->best = foreign;
		} else if (ptp_btca_ds_cmp(&foreign->dataset, &port->best->dataset) > 0) {
			port->best = foreign;
		} else {
			port_clear_foreign_clock_records(foreign);
		}
	}
	return port->best;
}

int ptp_port_add_foreign_tt(struct ptp_port *port, struct ptp_msg *msg)
{
	struct ptp_foreign_tt_clock *foreign = NULL;
	struct ptp_msg *last = NULL;
	int diff = 0;

	SYS_SLIST_FOR_EACH_CONTAINER(&port->foreign_list, foreign, node) {
		if (ptp_port_id_eq(&msg->header.src_port_id, &foreign->dataset.sender)) {
			break;
		}
	}

	if (!foreign) {
		LOG_DBG("Port %d has a new foreign timeTransmitter %s",
			port->port_ds.id.port_number,
			port_id_str(&msg->header.src_port_id));

		int ret = k_mem_slab_alloc(&foreign_tts_slab, (void **)&foreign, K_NO_WAIT);

		if (ret) {
			LOG_ERR("Couldn't allocate memory for new foreign timeTransmitter");
			return 0;
		}

		memset(foreign, 0, sizeof(*foreign));
		memcpy(&foreign->dataset.sender,
		       &msg->header.src_port_id,
		       sizeof(foreign->dataset.sender));
		k_fifo_init(&foreign->messages);
		foreign->port = port;

		sys_slist_append(&port->foreign_list, &foreign->node);
	}

	foreign_clock_cleanup(foreign);

	if (foreign->messages_count > 0) {
		last = (struct ptp_msg *)k_fifo_peek_tail(&foreign->messages);
		diff = ptp_msg_announce_cmp(&msg->announce, &last->announce);
	}

	if (!foreign_clock_msg_reserve(foreign, false)) {
		LOG_DBG("Port %d keeps no more messages of foreign timeTransmitters",
			port->port_ds.id.port_number);
		return 0;
	}

	foreign_clock_msg_add(foreign, msg);

	return (foreign->messages_count == FOREIGN_TIME_TRANSMITTER_THRESHOLD ? 1 : 0) || diff;
}

void ptp_port_free_foreign_tts(struct ptp_port *port)
{
	sys_snode_t *iter;
	struct ptp_foreign_tt_clock *foreign;

	while (!sys_slist_is_empty(&port->foreign_list)) {
		iter = sys_slist_get(&port->foreign_list);
		foreign = CONTAINER_OF(iter, struct ptp_foreign_tt_clock, node);
		port_clear_foreign_clock_records(foreign);

		k_mem_slab_free(&foreign_tts_slab, (void *)foreign);
	}
}

int ptp_port_update_current_time_transmitter(struct ptp_port *port, struct ptp_msg *msg)
{
	struct ptp_foreign_tt_clock *foreign = port->best;
	struct ptp_msg *last = NULL;
	int diff = 0;

	if (!foreign ||
	    !ptp_port_id_eq(&msg->header.src_port_id, &foreign->dataset.sender)) {
		return ptp_port_add_foreign_tt(port, msg);
	}

	/* The timeTransmitter address for unicast Delay_Req is learned only from
	 * Announce messages, the source addresses of Sync and Follow_Up messages
	 * might have been replaced by the address of a Transparent Clock.
	 */
	port_hybrid_tt_addr_update(port, msg);

	foreign_clock_cleanup(foreign);

	if (foreign->messages_count > 0) {
		/* Compared before the limit can release this message. */
		last = (struct ptp_msg *)k_fifo_peek_tail(&foreign->messages);
		diff = ptp_msg_announce_cmp(&msg->announce, &last->announce);
	}

	if (foreign_clock_msg_reserve(foreign, true)) {
		foreign_clock_msg_add(foreign, msg);
	}

	port_timer_set_timeout_random(&port->timers.announce,
				      port->port_ds.announce_receipt_timeout,
				      1,
				      port->port_ds.log_announce_interval);

	return diff;
}

int ptp_port_management_msg_process(struct ptp_port *port,
				    struct ptp_port *ingress,
				    struct ptp_msg *msg,
				    struct ptp_tlv_mgmt *tlv)
{
	int ret = 0;
	uint16_t target_port = msg->management.target_port_id.port_number;

	if (target_port != port->port_ds.id.port_number && target_port != 0xFFFF) {
		return ret;
	}

	if (ptp_mgmt_action(msg) == PTP_MGMT_SET) {
		ret = port_management_set(port, msg, tlv);
	} else {
		ret = ptp_port_management_resp(port, msg, tlv);
	}

	return ret;
}

int ptp_port_management_error(struct ptp_port *port, struct ptp_msg *msg, enum ptp_mgmt_err err)
{
	int ret;
	struct ptp_tlv *tlv;
	struct ptp_tlv_mgmt_err *mgmt_err;
	struct ptp_tlv_mgmt *mgmt = (struct ptp_tlv_mgmt *)msg->management.suffix;
	size_t length = offsetof(struct ptp_tlv_mgmt_err, display_data);

	struct ptp_msg *resp = port_management_resp_prepare(port, msg);

	if (!resp) {
		return -ENOMEM;
	}

	tlv = ptp_msg_add_tlv(resp, length);
	if (!tlv) {
		ptp_msg_unref(resp);
		return -ENOMEM;
	}

	mgmt_err = (struct ptp_tlv_mgmt_err *)tlv;

	mgmt_err->type = PTP_TLV_TYPE_MANAGEMENT_ERROR_STATUS;
	mgmt_err->length = length - sizeof(struct ptp_tlv);
	mgmt_err->err_id = err;
	mgmt_err->id = mgmt->id;

	ret = port_msg_send(port, resp, PTP_SOCKET_GENERAL);
	ptp_msg_unref(resp);

	if (ret) {
		return -EFAULT;
	}

	LOG_DBG("Port %d sends Menagement Error message", port->port_ds.id.port_number);
	return 0;
}

int ptp_port_management_resp(struct ptp_port *port, struct ptp_msg *req, struct ptp_tlv_mgmt *tlv)
{
	int ret;
	struct ptp_msg *resp = port_management_resp_prepare(port, req);

	if (!resp) {
		return -ENOMEM;
	}

	ret = port_management_resp_tlv_fill(port, req, resp, tlv);
	if (ret) {
		ptp_msg_unref(resp);
		return ret;
	}

	ret = port_msg_send(port, resp, PTP_SOCKET_GENERAL);
	ptp_msg_unref(resp);

	if (ret < 0) {
		return -EFAULT;
	}

	LOG_DBG("Port %d sends Menagement message response", port->port_ds.id.port_number);
	return 0;
}
