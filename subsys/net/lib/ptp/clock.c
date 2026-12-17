/*
 * Copyright (c) 2024 BayLibre SAS
 * Copyright (c) 2026 Philipp Steiner <philipp.steiner1987@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(ptp_clock, CONFIG_PTP_LOG_LEVEL);

#include <inttypes.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/zvfs/eventfd.h>

#include <zephyr/kernel.h>
#include <zephyr/drivers/ptp_clock.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/socket.h>
#include <zephyr/precision_timing/precision_clock_ptp.h>
#include <zephyr/precision_timing/precision_pi.h>
#include <zephyr/sys/slist.h>

#include "btca.h"
#include "clock.h"
#include "ddt.h"
#include "msg.h"
#include "port.h"
#include "tlv.h"
#include "transport.h"

#define MIN_NSEC_TO_TIMEINTERVAL (0xFFFF800000000000ULL)
#define MAX_NSEC_TO_TIMEINTERVAL (0x00007FFFFFFFFFFFULL)
#define INGRESS_TS_PHC_DELTA_GUARD_NS (5ULL * NSEC_PER_SEC)

/*
 * Servo acquisition policy:
 * - offsets above the step threshold are corrected by setting the clock;
 * - while unlocked, offsets above 100 ms are also corrected by setting the
 *   clock, because the PI output for them typically exceeds the PHC driver's
 *   rate range;
 * - three consecutive samples within 10 ms mark the frequency servo as locked;
 * - while locked, offsets above the outlier threshold are rejected, and two
 *   consecutive outliers reset the servo. The servo is then unlocked again,
 *   so the next sample is handled by the rules above.
 *
 * The 100 ms bound is an acquisition fast path, not the usable rate range of
 * the PHC, which depends on the PI gains and the clock driver. It is fixed and
 * does not follow the outlier threshold. Even below 100 ms, an unlocked servo
 * steps if the PI output is unrepresentable or the driver rejects the rate
 * with -EINVAL, -ERANGE or -ENOTSUP. Other errors reset the servo without
 * stepping; locked rate failures also only reset.
 * The PTP driver API does not specify range-error codes: -EINVAL is used by
 * existing range-checking drivers, but a driver reporting range rejection as
 * a generic error will retain the reset/reacquisition behavior.
 *
 * Lock is based on samples rather than elapsed time, so acquisition time follows
 * the configured Sync interval. These thresholds protect the PI controller from
 * bad timestamps; they are not clock-accuracy guarantees.
 */
#define SYNC_SERVO_STEP_THRESHOLD_NS ((int64_t)CONFIG_PTP_SERVO_STEP_THRESHOLD_MS * NSEC_PER_MSEC)
#define SYNC_SERVO_LOCK_OFFSET_NS (10LL * NSEC_PER_MSEC)
#define SYNC_SERVO_OUTLIER_NS ((int64_t)CONFIG_PTP_SERVO_OUTLIER_THRESHOLD_MS * NSEC_PER_MSEC)
#define SYNC_SERVO_UNLOCKED_STEP_NS (100LL * NSEC_PER_MSEC)
#define SYNC_SERVO_LOCK_SAMPLES 3U
#define SYNC_SERVO_OUTLIER_SAMPLES 2U

/*
 * With PTP_SERVO_SCALE_GAINS_BY_SYNC_INTERVAL, an elapsed time longer than this
 * many advertised Sync intervals is not used to scale the gains: after so many
 * missing samples the next one is handled like a first sample.
 */
#define SYNC_SERVO_MAX_INTERVALS 16

/*
 * Shortest elapsed time used to scale the gains, in seconds: 2^-10 s, the
 * shortest Sync interval the port accepts (PTP_LOG_MSG_INTERVAL_MIN in port.c).
 * The gains are divided by the elapsed time, so two samples a few microseconds
 * apart would otherwise multiply them by 10^5 or more. It does not depend on the
 * advertised interval, which unicast Sync messages do not give.
 */
#define SYNC_SERVO_MIN_INTERVAL_S (1.0 / 1024.0)

/*
 * Range of the advertised Sync interval used to scale the gains, in log2 seconds:
 * the range the port accepts from multicast Sync messages (PTP_LOG_MSG_INTERVAL_MIN
 * and PTP_LOG_MSG_INTERVAL_MAX in port.c). A management SET of the interval is not
 * limited to it, and a value far outside would scale the gains by up to 2^63.
 */
#define SYNC_SERVO_MIN_LOG_INTERVAL (-10)
#define SYNC_SERVO_MAX_LOG_INTERVAL 22

/**
 * @brief PTP Clock structure.
 */
struct ptp_clock {
	const struct device	    *phc;
	struct ptp_default_ds	    default_ds;
	struct ptp_current_ds	    current_ds;
	struct ptp_parent_ds	    parent_ds;
	struct ptp_time_prop_ds	    time_prop_ds;
	struct ptp_dataset	    dataset;
	struct ptp_foreign_tt_clock *best;
	sys_slist_t		    ports_list;
	struct zsock_pollfd	    pollfd[1 + 2 * CONFIG_PTP_NUM_PORTS];
	struct k_work timeout_work;
	struct {
		struct ptp_port_id sender;
		ptp_clk_id grandmaster;
		/* Local port that receives the selected time transmitter */
		struct ptp_port_id receiver;
		bool valid;
	} selected_tt;
	bool			    pollfd_valid;
	bool			    state_decision_event;
	uint8_t			    time_src;
	struct {
		uint64_t	    t1;
		uint64_t	    t2;
		uint64_t	    t3;
		uint64_t	    t4;
	} timestamp;			/* latest timestamps in nanoseconds */
	struct precision_clock_ptp_adapter precision_clock;
	struct precision_pi pi;
	uint8_t sync_servo_lock_samples;
	uint8_t sync_servo_outlier_samples;
	bool sync_servo_locked;
	int8_t sync_log_interval;
	/* Sync origin time of the last sample applied by the servo, 0 if none */
	uint64_t sync_servo_last_t1;
};

__maybe_unused static struct ptp_clock ptp_clk = { 0 };
char str_clock_id[] = "FF:FF:FF:FF:FF:FF:FF:FF";

static int clock_generate_id(ptp_clk_id *clock_id, struct net_if *iface)
{
	struct net_linkaddr *addr = net_if_get_link_addr(iface);

	if (addr) {
		clock_id->id[0] = addr->addr[0];
		clock_id->id[1] = addr->addr[1];
		clock_id->id[2] = addr->addr[2];
		clock_id->id[3] = 0xFF;
		clock_id->id[4] = 0xFE;
		clock_id->id[5] = addr->addr[3];
		clock_id->id[6] = addr->addr[4];
		clock_id->id[7] = addr->addr[5];
		return 0;
	}
	return -1;
}

static const char *clock_id_str(ptp_clk_id *clock_id)
{
	uint8_t *cid = clock_id->id;

	snprintk(str_clock_id, sizeof(str_clock_id), "%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X",
		 cid[0],
		 cid[1],
		 cid[2],
		 cid[3],
		 cid[4],
		 cid[5],
		 cid[6],
		 cid[7]);

	return str_clock_id;
}

static ptp_timeinterval clock_ns_to_timeinterval(int64_t val)
{
	if (val < (int64_t)MIN_NSEC_TO_TIMEINTERVAL) {
		val = MIN_NSEC_TO_TIMEINTERVAL;
	} else if (val > (int64_t)MAX_NSEC_TO_TIMEINTERVAL) {
		val = MAX_NSEC_TO_TIMEINTERVAL;
	}

	return (uint64_t)val << 16;
}

static bool clock_selected_tt_matches(const struct ptp_foreign_tt_clock *best)
{
	return ptp_clk.selected_tt.valid &&
	       ptp_port_id_eq(&ptp_clk.selected_tt.sender, &best->dataset.sender) &&
	       ptp_clock_id_eq(&ptp_clk.selected_tt.grandmaster, &best->dataset.clk_id) &&
	       ptp_port_id_eq(&ptp_clk.selected_tt.receiver, &best->dataset.receiver);
}

static void clock_servo_restart(void);

static void clock_selected_tt_update(const struct ptp_foreign_tt_clock *best, bool receiver_entered)
{
	/* A port that becomes a time receiver again, after a loss of the time
	 * transmitter or a fault of the port, can reach the same time transmitter
	 * through another path, so the state of the previous path is not used again.
	 */
	if (!clock_selected_tt_matches(best) || receiver_entered) {
		/* The E2E path delay and its timestamps belong to the previous path
		 * (time transmitter or receiver port). With no mean delay, the PHC is
		 * not disciplined until a delay sample of the new path is valid.
		 */
		memset(&ptp_clk.timestamp, 0, sizeof(ptp_clk.timestamp));
		ptp_clk.current_ds.mean_delay = 0;
		/* Do not keep the rate correction of the last offset of the previous
		 * path: it makes the first delay samples of the new path wrong by half
		 * of that rate times the time from the Sync to the Delay_Req, and with
		 * no mean delay no Sync can correct it. The restart also clears the
		 * origin time of the last servo sample, which is in the time base of
		 * the previous time transmitter.
		 */
		clock_servo_restart();
	}

	ptp_clk.selected_tt.sender = best->dataset.sender;
	ptp_clk.selected_tt.grandmaster = best->dataset.clk_id;
	ptp_clk.selected_tt.receiver = best->dataset.receiver;
	ptp_clk.selected_tt.valid = true;
}

static int clock_forward_msg(struct ptp_port *ingress,
			     struct ptp_port *port,
			     struct ptp_msg *msg,
			     bool *network_byte_order)
{
	if (ingress == port) {
		return 0;
	}

	if (*network_byte_order == false) {
		ptp_msg_pre_send(msg);
		*network_byte_order = true;
	}

	return ptp_transport_send(port, msg, PTP_SOCKET_GENERAL);
}

static void clock_forward_management_msg(struct ptp_port *port, struct ptp_msg *msg)
{
	int length;
	struct ptp_port *iter;
	bool net_byte_ord = false;
	enum ptp_port_state state = ptp_port_state(port);

	if (ptp_clock_type() != PTP_CLOCK_TYPE_BOUNDARY) {
		/* Clocks other than Boundary Clock shouldn't retransmit messages. */
		return;
	}

	if (msg->header.flags[0] & PTP_MSG_UNICAST_FLAG) {
		return;
	}

	if (msg->management.boundary_hops &&
	    (state == PTP_PS_GRAND_MASTER ||
	     state == PTP_PS_TIME_TRANSMITTER ||
	     state == PTP_PS_PRE_TIME_TRANSMITTER ||
	     state == PTP_PS_TIME_RECEIVER ||
	     state == PTP_PS_UNCALIBRATED)) {
		length = msg->header.msg_length;
		msg->management.boundary_hops--;

		SYS_SLIST_FOR_EACH_CONTAINER(&ptp_clk.ports_list, iter, node) {
			if (clock_forward_msg(port, iter, msg, &net_byte_ord)) {
				LOG_ERR("Failed to forward message to %d Port",
					iter->port_ds.id.port_number);
			}
		}

		if (net_byte_ord) {
			ptp_msg_post_recv(port, msg, length);
			msg->management.boundary_hops++;
		}
	}
}

static int clock_management_set(struct ptp_port *port,
				struct ptp_msg *req,
				struct ptp_tlv_mgmt *tlv)
{
	bool send_resp = false;

	switch (tlv->id) {
	case PTP_MGMT_PRIORITY1:
		ptp_clk.default_ds.priority1 = *tlv->data;
		send_resp = true;
		break;
	case PTP_MGMT_PRIORITY2:
		ptp_clk.default_ds.priority2 = *tlv->data;
		send_resp = true;
		break;
	default:
		break;
	}

	return send_resp ? ptp_port_management_resp(port, req, tlv) : 0;
}

static void clock_update_grandmaster(void)
{
	memset(&ptp_clk.current_ds, 0, sizeof(struct ptp_current_ds));

	memcpy(&ptp_clk.parent_ds.port_id.clk_id,
	       &ptp_clk.default_ds.clk_id,
	       sizeof(ptp_clk_id));
	memcpy(&ptp_clk.parent_ds.gm_id,
	       &ptp_clk.default_ds.clk_id,
	       sizeof(ptp_clk_id));
	ptp_clk.parent_ds.port_id.port_number = 0;
	ptp_clk.parent_ds.gm_clk_quality = ptp_clk.default_ds.clk_quality;
	ptp_clk.parent_ds.gm_priority1 = ptp_clk.default_ds.priority1;
	ptp_clk.parent_ds.gm_priority2 = ptp_clk.default_ds.priority2;

	ptp_clk.time_prop_ds.current_utc_offset = 37; /* IEEE 1588-2019 9.4 */
	ptp_clk.time_prop_ds.time_src = ptp_clk.time_src;
	ptp_clk.time_prop_ds.flags = 0;
}

static void clock_update_time_receiver(void)
{
	struct ptp_msg *best_msg = (struct ptp_msg *)k_fifo_peek_tail(&ptp_clk.best->messages);

	ptp_clk.current_ds.steps_rm = 1 + ptp_clk.best->dataset.steps_rm;

	memcpy(&ptp_clk.parent_ds.gm_id,
	       &best_msg->announce.gm_id,
	       sizeof(best_msg->announce.gm_id));
	memcpy(&ptp_clk.parent_ds.port_id,
	       &ptp_clk.best->dataset.sender,
	       sizeof(ptp_clk.best->dataset.sender));
	ptp_clk.parent_ds.gm_clk_quality = best_msg->announce.gm_clk_quality;
	ptp_clk.parent_ds.gm_priority1 = best_msg->announce.gm_priority1;
	ptp_clk.parent_ds.gm_priority2 = best_msg->announce.gm_priority2;

	ptp_clk.time_prop_ds.current_utc_offset = best_msg->announce.current_utc_offset;
	ptp_clk.time_prop_ds.flags = best_msg->header.flags[1];
}

static void clock_check_pollfd(void)
{
	struct ptp_port *port;
	struct zsock_pollfd *fd = &ptp_clk.pollfd[1];

	if (ptp_clk.pollfd_valid) {
		return;
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&ptp_clk.ports_list, port, node) {
		for (int i = 0; i < PTP_SOCKET_CNT; i++) {
			fd->fd = port->socket[i];
			fd->events = ZSOCK_POLLIN | ZSOCK_POLLPRI;
			fd++;
		}
	}

	ptp_clk.pollfd_valid = true;
}

static void clock_notify_worker(void)
{
	if (ptp_clk.pollfd[0].events != ZSOCK_POLLIN) {
		return;
	}

	zvfs_eventfd_write(ptp_clk.pollfd[0].fd, 1);
}

static void clock_timeout_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	clock_notify_worker();
}

const struct ptp_clock *ptp_clock_init(void)
{
	struct ptp_default_ds *dds = &ptp_clk.default_ds;
	struct ptp_parent_ds *pds  = &ptp_clk.parent_ds;
	struct net_if *iface = net_if_get_first_by_type(&NET_L2_GET_NAME(ETHERNET));

	ptp_clk.time_src = (enum ptp_time_src)PTP_TIME_SRC_INTERNAL_OSC;

	/* Initialize Default Dataset. */
	int ret = clock_generate_id(&dds->clk_id, iface);

	if (ret) {
		LOG_ERR("Couldn't assign Clock Identity.");
		return NULL;
	}

	dds->type = (enum ptp_clock_type)CONFIG_PTP_CLOCK_TYPE;
	dds->n_ports = 0;
	dds->time_receiver_only = IS_ENABLED(CONFIG_PTP_TIME_RECEIVER_ONLY) ? true : false;

	dds->clk_quality.cls = dds->time_receiver_only ? 255 : 248;
	dds->clk_quality.accuracy = CONFIG_PTP_CLOCK_ACCURACY;
	/* 0xFFFF means that value has not been computed - IEEE 1588-2019 7.6.3.3 */
	dds->clk_quality.offset_scaled_log_variance = 0xFFFF;

	dds->max_steps_rm = 255;

	dds->priority1 = CONFIG_PTP_PRIORITY1;
	dds->priority2 = CONFIG_PTP_PRIORITY2;
	dds->domain = CONFIG_PTP_DOMAIN_NUMBER;

	/* Initialize Parent Dataset. */
	clock_update_grandmaster();
	pds->obsreved_parent_offset_scaled_log_variance = 0xFFFF;
	pds->obsreved_parent_clk_phase_change_rate = 0x7FFFFFFF;
	/* Parent statistics haven't been measured - IEEE 1588-2019 7.6.4.2 */
	pds->stats = false;

	ptp_clk.phc = net_eth_get_ptp_clock(iface);
	if (!ptp_clk.phc) {
		LOG_ERR("Couldn't get PTP HW Clock for the interface.");
		return NULL;
	}
	ptp_clk.selected_tt.valid = false;

	precision_clock_ptp_init(&ptp_clk.precision_clock, ptp_clk.phc);

	precision_pi_init(&ptp_clk.pi, (double)CONFIG_PRECISION_TIMING_PI_KP / 1000.0,
			  (double)CONFIG_PRECISION_TIMING_PI_KI / 1000.0);
	precision_pi_set_limits(&ptp_clk.pi,
				(double)CONFIG_PRECISION_TIMING_PI_INTEGRAL_LIMIT_PPM * 1000.0,
				(double)CONFIG_PRECISION_TIMING_PI_OUTPUT_LIMIT_PPM * 1000.0);
	ptp_clk.sync_log_interval = CONFIG_PTP_SYNC_LOG_INTERVAL;

	ret = zvfs_eventfd(0, ZVFS_EFD_NONBLOCK);
	if (ret < 0) {
		LOG_ERR("Failed to create event fd (err %d)", -errno);
		return NULL;
	}
	ptp_clk.pollfd[0].fd = ret;
	ptp_clk.pollfd[0].events = ZSOCK_POLLIN;
	k_work_init(&ptp_clk.timeout_work, clock_timeout_work_handler);

	sys_slist_init(&ptp_clk.ports_list);
	LOG_DBG("PTP Clock %s initialized", clock_id_str(&dds->clk_id));
	return &ptp_clk;
}

struct zsock_pollfd *ptp_clock_poll_sockets(void)
{
	int ret;

	clock_check_pollfd();
	ret = zsock_poll(ptp_clk.pollfd, PTP_SOCKET_CNT * ptp_clk.default_ds.n_ports + 1, -1);
	if (ret > 0 && ptp_clk.pollfd[0].revents) {
		zvfs_eventfd_t value;

		zvfs_eventfd_read(ptp_clk.pollfd[0].fd, &value);
	}

	return &ptp_clk.pollfd[1];
}

void ptp_clock_handle_state_decision_evt(void)
{
	struct ptp_foreign_tt_clock *best = NULL, *foreign;
	struct ptp_port *port;
	bool receiver_selected = false;
	bool receiver_entered = false;
	bool tt_changed;

	if (!ptp_clk.state_decision_event) {
		return;
	}

	if (sys_slist_is_empty(&ptp_clk.ports_list)) {
		ptp_clk.best = NULL;
		ptp_clk.selected_tt.valid = false;
		ptp_clk.state_decision_event = false;
		return;
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&ptp_clk.ports_list, port, node) {
		foreign = ptp_port_best_foreign(port);
		if (!foreign) {
			continue;
		}
		if (!best || ptp_btca_ds_cmp(&foreign->dataset, &best->dataset) > 0) {
			best = foreign;
		}
	}

	ptp_clk.best = best;
	tt_changed = best != NULL && ptp_clk.selected_tt.valid &&
		     !clock_selected_tt_matches(best);

	SYS_SLIST_FOR_EACH_CONTAINER(&ptp_clk.ports_list, port, node) {
		/* Read before the event below changes it */
		enum ptp_port_state prev_state = port->port_ds.state;
		enum ptp_port_state state;
		enum ptp_port_event event;

		state = ptp_btca_state_decision(port);

		switch (state) {
		case PTP_PS_LISTENING:
			event = PTP_EVT_NONE;
			break;
		case PTP_PS_GRAND_MASTER:
			clock_update_grandmaster();
			event = PTP_EVT_RS_GRAND_MASTER;
			break;
		case PTP_PS_TIME_TRANSMITTER:
			event = PTP_EVT_RS_TIME_TRANSMITTER;
			break;
		case PTP_PS_TIME_RECEIVER:
			receiver_selected = true;
			receiver_entered = prev_state != PTP_PS_TIME_RECEIVER &&
					   prev_state != PTP_PS_UNCALIBRATED;
			clock_update_time_receiver();
			event = PTP_EVT_RS_TIME_RECEIVER;
			break;
		case PTP_PS_PASSIVE:
			event = PTP_EVT_RS_PASSIVE;
			break;
		default:
			event = PTP_EVT_FAULT_DETECTED;
			break;
		}

		ptp_port_event_handle(port, event, tt_changed && state == PTP_PS_TIME_RECEIVER);
	}

	/* With no time receiver port, the identity of the selected time transmitter
	 * stays, so that it is not a change for the port when it comes back, and
	 * the PHC rate stays for the holdover.
	 */
	if (receiver_selected) {
		clock_selected_tt_update(best, receiver_entered);
	}

	ptp_clk.state_decision_event = false;
}

int ptp_clock_management_msg_process(struct ptp_port *port, struct ptp_msg *msg)
{
	static const ptp_clk_id all_ones = {
		.id = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}
	};
	int ret;
	bool state_decision_required = false;
	enum ptp_mgmt_op action = ptp_mgmt_action(msg);
	struct ptp_port_id *target_port = &msg->management.target_port_id;
	const struct ptp_default_ds *dds = ptp_clock_default_ds();
	struct ptp_tlv_mgmt *mgmt = (struct ptp_tlv_mgmt *)msg->management.suffix;
	struct ptp_port *iter;

	if (!ptp_clock_id_eq(&dds->clk_id, &target_port->clk_id) &&
	    !ptp_clock_id_eq(&target_port->clk_id, &all_ones)) {
		return state_decision_required;
	}

	if (sys_slist_len(&msg->tlvs) != 1) {
		/* IEEE 1588-2019 15.3.2 - PTP mgmt msg transports single mgmt TLV */
		return state_decision_required;
	}

	clock_forward_management_msg(port, msg);

	switch (action) {
	case PTP_MGMT_SET:
		ret = clock_management_set(port, msg, mgmt);
		if (ret < 0) {
			return state_decision_required;
		}
		state_decision_required = ret ? true : false;
		break;
	case PTP_MGMT_GET:
		__fallthrough;
	case PTP_MGMT_CMD:
		break;
	default:
		return state_decision_required;
	}

	switch (mgmt->id) {
	case PTP_MGMT_CLOCK_DESCRIPTION:
		__fallthrough;
	case PTP_MGMT_USER_DESCRIPTION:
		__fallthrough;
	case PTP_MGMT_SAVE_IN_NON_VOLATILE_STORAGE:
		__fallthrough;
	case PTP_MGMT_RESET_NON_VOLATILE_STORAGE:
		__fallthrough;
	case PTP_MGMT_INITIALIZE:
		__fallthrough;
	case PTP_MGMT_FAULT_LOG:
		__fallthrough;
	case PTP_MGMT_FAULT_LOG_RESET:
		__fallthrough;
	case PTP_MGMT_DOMAIN:
		__fallthrough;
	case PTP_MGMT_TIME_RECEIVER_ONLY:
		__fallthrough;
	case PTP_MGMT_ANNOUNCE_RECEIPT_TIMEOUT:
		__fallthrough;
	case PTP_MGMT_VERSION_NUMBER:
		__fallthrough;
	case PTP_MGMT_ENABLE_PORT:
		__fallthrough;
	case PTP_MGMT_DISABLE_PORT:
		__fallthrough;
	case PTP_MGMT_TIME:
		__fallthrough;
	case PTP_MGMT_CLOCK_ACCURACY:
		__fallthrough;
	case PTP_MGMT_UTC_PROPERTIES:
		__fallthrough;
	case PTP_MGMT_TRACEBILITY_PROPERTIES:
		__fallthrough;
	case PTP_MGMT_TIMESCALE_PROPERTIES:
		__fallthrough;
	case PTP_MGMT_UNICAST_NEGOTIATION_ENABLE:
		__fallthrough;
	case PTP_MGMT_PATH_TRACE_LIST:
		__fallthrough;
	case PTP_MGMT_PATH_TRACE_ENABLE:
		__fallthrough;
	case PTP_MGMT_GRANDMASTER_CLUSTER_TABLE:
		__fallthrough;
	case PTP_MGMT_UNICAST_TIME_TRANSMITTER_TABLE:
		__fallthrough;
	case PTP_MGMT_UNICAST_TIME_TRANSMITTER_MAX_TABLE_SIZE:
		__fallthrough;
	case PTP_MGMT_ACCEPTABLE_TIME_TRANSMITTER_TABLE:
		__fallthrough;
	case PTP_MGMT_ACCEPTABLE_TIME_TRANSMITTER_TABLE_ENABLED:
		__fallthrough;
	case PTP_MGMT_ACCEPTABLE_TIME_TRANSMITTER_MAX_TABLE_SIZE:
		__fallthrough;
	case PTP_MGMT_ALTERNATE_TIME_TRANSMITTER:
		__fallthrough;
	case PTP_MGMT_ALTERNATE_TIME_OFFSET_ENABLE:
		__fallthrough;
	case PTP_MGMT_ALTERNATE_TIME_OFFSET_NAME:
		__fallthrough;
	case PTP_MGMT_ALTERNATE_TIME_OFFSET_MAX_KEY:
		__fallthrough;
	case PTP_MGMT_ALTERNATE_TIME_OFFSET_PROPERTIES:
		__fallthrough;
	case PTP_MGMT_EXTERNAL_PORT_CONFIGURATION_ENABLED:
		__fallthrough;
	case PTP_MGMT_TIME_TRANSMITTER_ONLY:
		__fallthrough;
	case PTP_MGMT_HOLDOVER_UPGRADE_ENABLE:
		__fallthrough;
	case PTP_MGMT_EXT_PORT_CONFIG_PORT_DATA_SET:
		__fallthrough;
	case PTP_MGMT_TRANSPARENT_CLOCK_DEFAULT_DATA_SET:
		__fallthrough;
	case PTP_MGMT_TRANSPARENT_CLOCK_PORT_DATA_SET:
		__fallthrough;
	case PTP_MGMT_PRIMARY_DOMAIN:
		ptp_port_management_error(port, msg, PTP_MGMT_ERR_NOT_SUPPORTED);
		break;
	default:
		if (target_port->port_number == port->port_ds.id.port_number) {
			ptp_port_management_msg_process(port, port, msg, mgmt);
		} else if (target_port->port_number == UINT16_MAX) {
			SYS_SLIST_FOR_EACH_CONTAINER(&ptp_clk.ports_list, iter, node) {
				if (ptp_port_management_msg_process(iter, port, msg, mgmt)) {
					break;
				}
			}
		}
		break;
	}

	return state_decision_required;
}

static void clock_servo_clear_lock(void)
{
	ptp_clk.sync_servo_last_t1 = 0U;
	ptp_clk.sync_servo_lock_samples = 0;
	ptp_clk.sync_servo_outlier_samples = 0;
	ptp_clk.sync_servo_locked = false;
}

static void clock_servo_reset(void)
{
	int ret;

	precision_pi_reset(&ptp_clk.pi);
	clock_servo_clear_lock();

	ret = precision_clock_adjust_rate(precision_clock_ptp_get(&ptp_clk.precision_clock), 0);
	if (ret < 0) {
		LOG_WRN_RATELIMIT("Failed to reset PHC rate to nominal (err %d)", ret);
	}
}

/* Start the servo again for a new path.
 *
 * The integral term of a locked servo is its estimate of the frequency error
 * of the local clock. It does not depend on the path and is almost the same for
 * another time transmitter. Keep it, and apply it as the rate, so that the PHC
 * does not drift by this error until the new path is valid. Before the lock,
 * the integral term can still hold a large part of the correction of the first
 * offset, so start at the nominal rate.
 *
 * The lock flag stays set after a large offset that the servo accepts, but the
 * integral term then also holds a part of the correction of that offset. Such an
 * offset clears the lock count, so the last offsets must be in the lock range too.
 */
static void clock_servo_restart(void)
{
	int64_t scaled_ppm;
	int ret;

	if (!ptp_clk.sync_servo_locked ||
	    ptp_clk.sync_servo_lock_samples < SYNC_SERVO_LOCK_SAMPLES) {
		clock_servo_reset();
		return;
	}

	ret = precision_clock_ppb_to_scaled_ppm(ptp_clk.pi.integral, &scaled_ppm);
	if (ret == 0) {
		ret = precision_clock_adjust_rate(precision_clock_ptp_get(&ptp_clk.precision_clock),
						  scaled_ppm);
	}
	if (ret < 0) {
		LOG_WRN_RATELIMIT("Failed to keep the learned PHC rate (err %d)", ret);
		clock_servo_reset();
		return;
	}

	clock_servo_clear_lock();
}

static void clock_servo_update_lock(int64_t offset)
{
	if (llabs(offset) > SYNC_SERVO_LOCK_OFFSET_NS) {
		ptp_clk.sync_servo_lock_samples = 0;
		return;
	}

	if (ptp_clk.sync_servo_lock_samples < SYNC_SERVO_LOCK_SAMPLES) {
		ptp_clk.sync_servo_lock_samples++;
	}

	if (!ptp_clk.sync_servo_locked &&
	    ptp_clk.sync_servo_lock_samples >= SYNC_SERVO_LOCK_SAMPLES) {
		ptp_clk.sync_servo_locked = true;
	}
}

void ptp_clock_sync_interval_set(int8_t log_sync_interval)
{
	ptp_clk.sync_log_interval = log_sync_interval;
}

/* Advertised Sync interval in seconds, limited to the range the port accepts */
static double clock_servo_advertised_interval_s(void)
{
	int8_t log_interval = CLAMP(ptp_clk.sync_log_interval, SYNC_SERVO_MIN_LOG_INTERVAL,
				    SYNC_SERVO_MAX_LOG_INTERVAL);

	if (log_interval < 0) {
		return 1.0 / (double)BIT(-log_interval);
	}

	return (double)BIT(log_interval);
}

/*
 * Time since the last sample applied by the servo, in seconds, for scaling the
 * PI gains. It is measured on the Sync origin timestamps, the time of the time
 * transmitter, so lost Syncs and rejected samples count. The advertised Sync
 * interval is used when there is no previous sample (first one, after a servo
 * reset or a time transmitter change) or the elapsed time is too long to be
 * plausible. A shorter elapsed time than SYNC_SERVO_MIN_INTERVAL_S is raised to it.
 */
static double clock_servo_interval_s(void)
{
	double advertised_s = clock_servo_advertised_interval_s();
	uint64_t t1 = ptp_clk.timestamp.t1;
	double elapsed_s;

	if ((ptp_clk.sync_servo_last_t1 == 0U) || (t1 <= ptp_clk.sync_servo_last_t1)) {
		return advertised_s;
	}

	elapsed_s = (double)(t1 - ptp_clk.sync_servo_last_t1) / (double)NSEC_PER_SEC;
	if (elapsed_s > (SYNC_SERVO_MAX_INTERVALS * advertised_s)) {
		return advertised_s;
	}

	if (elapsed_s < SYNC_SERVO_MIN_INTERVAL_S) {
		return SYNC_SERVO_MIN_INTERVAL_S;
	}

	return elapsed_s;
}

static uint64_t clock_abs_delta_u64(uint64_t a, uint64_t b)
{
	return a >= b ? a - b : b - a;
}

static void clock_update_neighbor_rate_ratio(struct ptp_port *port, int64_t resp_origin_ns,
					     int64_t resp_ingress_ns)
{
	if (!port->pdelay_prev_rate_sample_valid) {
		port->neighbor_rate_ratio = 1.0;
		port->neighbor_rate_ratio_valid = false;
		port->pdelay_prev_resp_origin_ns = resp_origin_ns;
		port->pdelay_prev_resp_ingress_ns = resp_ingress_ns;
		port->pdelay_prev_rate_sample_valid = true;
		return;
	}

	int64_t peer_delta = resp_origin_ns - port->pdelay_prev_resp_origin_ns;
	int64_t local_delta = resp_ingress_ns - port->pdelay_prev_resp_ingress_ns;

	port->pdelay_prev_resp_origin_ns = resp_origin_ns;
	port->pdelay_prev_resp_ingress_ns = resp_ingress_ns;

	if (peer_delta <= 0 || local_delta <= 0) {
		port->neighbor_rate_ratio = 1.0;
		port->neighbor_rate_ratio_valid = false;
		return;
	}

	port->neighbor_rate_ratio = (double)peer_delta / (double)local_delta;
	port->neighbor_rate_ratio_valid = true;
}

static __noinline void clock_log_ingress_fallback(uint64_t ingress,
					  precision_time_t current_time,
					  uint64_t ingress_phc_delta,
					  bool ingress_ts_valid)
{
	LOG_WRN_RATELIMIT("Ingress timestamp fallback (%s): ingress=%" PRIu64
			  ".%09u phc_now=%" PRIu64 ".%09u |ingress-phc|=%" PRIu64 "ns",
			  ingress_ts_valid ? "out-of-range" : "missing",
			  ingress / NSEC_PER_SEC, (uint32_t)(ingress % NSEC_PER_SEC),
			  (uint64_t)(current_time / NSEC_PER_SEC),
			  (uint32_t)(current_time % NSEC_PER_SEC), ingress_phc_delta);
}

static __noinline int clock_step(const struct precision_clock *precision_clk,
				 precision_time_t sampled_time, int64_t offset, int64_t delay,
				 uint64_t phc_now_ns)
{
	precision_time_t current_time;
	precision_time_t target_time;
	int ret;

	LOG_WRN_RATELIMIT("Clock offset exceeds servo range (step threshold %d ms, t1=%" PRIu64
			  ".%09u t2=%" PRIu64 ".%09u delay=%lldns offset=%lldns phc_now=%" PRIu64
			  ".%09u |t2-phc|=%" PRIu64 "ns)",
			  CONFIG_PTP_SERVO_STEP_THRESHOLD_MS,
			  ptp_clk.timestamp.t1 / NSEC_PER_SEC,
			  (uint32_t)(ptp_clk.timestamp.t1 % NSEC_PER_SEC),
			  ptp_clk.timestamp.t2 / NSEC_PER_SEC,
			  (uint32_t)(ptp_clk.timestamp.t2 % NSEC_PER_SEC), delay, offset,
			  (uint64_t)(sampled_time / NSEC_PER_SEC),
			  (uint32_t)(sampled_time % NSEC_PER_SEC),
			  clock_abs_delta_u64(ptp_clk.timestamp.t2, phc_now_ns));

	ret = precision_clock_read(precision_clk, &current_time);
	if (ret < 0) {
		LOG_WRN_RATELIMIT("Failed to read PHC time for clock step (err %d)", ret);
		return ret;
	}

	ret = precision_time_sub(current_time, offset, &target_time);
	if (ret < 0) {
		LOG_WRN_RATELIMIT("Failed to calculate PHC time for clock step (err %d)", ret);
		return ret;
	}

	ret = precision_clock_set(precision_clk, target_time);
	if (ret < 0) {
		LOG_WRN_RATELIMIT("Failed to set PHC time (err %d)", ret);
		return ret;
	}

	/* A hard step invalidates the timestamps used by the E2E delay path and
	 * any accumulated frequency correction from the previous time base.
	 */
	memset(&ptp_clk.timestamp, 0, sizeof(ptp_clk.timestamp));
	ptp_clk.current_ds.mean_delay = 0;
	clock_servo_reset();

	LOG_WRN("Set clock time: %" PRIu64 ".%09u", (uint64_t)(target_time / NSEC_PER_SEC),
		(uint32_t)(target_time % NSEC_PER_SEC));

	return 0;
}

/* Apply a PI frequency correction for offset.
 *
 * Returns 0 if a rate adjustment was applied, or if the offset was handled by
 * the locked-outlier policy. Returns a negative errno if the requested rate
 * could not be applied. The PI integral has already been updated on failure;
 * the caller must step or reset the servo before using another sample.
 */
static __noinline int clock_adjust_rate(const struct precision_clock *precision_clk,
					int64_t offset)
{
	double ppb;
	int64_t scaled_ppm;
	int ret;

	LOG_DBG("Offset %lldns", offset);
	ptp_clk.current_ds.offset_from_tt = clock_ns_to_timeinterval(offset);

	if (ptp_clk.sync_servo_locked && llabs(offset) > SYNC_SERVO_OUTLIER_NS) {
		ptp_clk.sync_servo_outlier_samples++;
		LOG_WRN("Rejecting sync outlier after servo lock: offset=%lldns (%u/%u)",
			offset, (unsigned int)ptp_clk.sync_servo_outlier_samples,
			SYNC_SERVO_OUTLIER_SAMPLES);
		if (ptp_clk.sync_servo_outlier_samples >= SYNC_SERVO_OUTLIER_SAMPLES) {
			clock_servo_reset();
		}
		return 0;
	}

	ptp_clk.sync_servo_outlier_samples = 0;

	if (IS_ENABLED(CONFIG_PTP_SERVO_SCALE_GAINS_BY_SYNC_INTERVAL)) {
		ppb = precision_pi_update_interval(&ptp_clk.pi, -offset, clock_servo_interval_s());
	} else {
		ppb = precision_pi_update(&ptp_clk.pi, -offset);
	}
	ret = precision_clock_ppb_to_scaled_ppm(ppb, &scaled_ppm);
	if (ret < 0) {
		LOG_WRN_RATELIMIT("PTP PI output is out of range (ppb=%f)", ppb);
		return ret;
	}

	ret = precision_clock_adjust_rate(precision_clk, scaled_ppm);
	if (ret < 0) {
		LOG_WRN_RATELIMIT("Failed to adjust PHC rate for offset %lldns (ppb=%f err %d)",
				  offset, ppb, ret);
		return ret;
	}

	ptp_clk.sync_servo_last_t1 = ptp_clk.timestamp.t1;
	clock_servo_update_lock(offset);

	return 0;
}

static void clock_synchronize_with_delay(uint64_t ingress, uint64_t egress,
					 ptp_timeinterval mean_delay, bool ingress_ts_valid)
{
	const struct precision_clock *precision_clk =
		precision_clock_ptp_get(&ptp_clk.precision_clock);
	precision_time_t current_time;
	int64_t offset;
	int ret;
	int64_t delay = mean_delay >> 16;
	uint64_t phc_now_ns;
	uint64_t ingress_phc_delta;

	ret = precision_clock_read(precision_clk, &current_time);
	if (ret < 0) {
		LOG_WRN_RATELIMIT("Failed to read PHC time (err %d)", ret);
		return;
	}

	phc_now_ns = (uint64_t)current_time;
	ingress_phc_delta = clock_abs_delta_u64(ingress, phc_now_ns);

	if (!ingress_ts_valid || ingress_phc_delta > INGRESS_TS_PHC_DELTA_GUARD_NS) {
		clock_log_ingress_fallback(ingress, current_time, ingress_phc_delta,
					   ingress_ts_valid);

		ingress = phc_now_ns;
		ingress_phc_delta = 0;
	}

	ptp_clk.timestamp.t1 = egress;
	ptp_clk.timestamp.t2 = ingress;

	if (mean_delay == 0) {
		return;
	}

	offset = (int64_t)(ptp_clk.timestamp.t2 - ptp_clk.timestamp.t1) - delay;

	/* If diff is too big for the frequency servo, ptp_clk needs to be set first. */
	if (offset > SYNC_SERVO_STEP_THRESHOLD_NS || offset < -SYNC_SERVO_STEP_THRESHOLD_NS ||
	    (!ptp_clk.sync_servo_locked &&
	     (offset > SYNC_SERVO_UNLOCKED_STEP_NS || offset < -SYNC_SERVO_UNLOCKED_STEP_NS))) {
		clock_step(precision_clk, current_time, offset, delay, phc_now_ns);
		return;
	}

	ret = clock_adjust_rate(precision_clk, offset);
	if (ret >= 0) {
		return;
	}

	if (ptp_clk.sync_servo_locked || (ret != -EINVAL && ret != -ERANGE && ret != -ENOTSUP)) {
		clock_servo_reset();
		return;
	}

	/* Only range/unsupported errors justify a step during acquisition.
	 * Hardware failures may affect rate adjustment without affecting set().
	 */
	ret = clock_step(precision_clk, current_time, offset, delay, phc_now_ns);
	if (ret < 0) {
		clock_servo_reset();
	}
}

void ptp_clock_synchronize(uint64_t ingress, uint64_t egress, bool ingress_ts_valid)
{
	clock_synchronize_with_delay(ingress, egress, ptp_clk.current_ds.mean_delay,
				     ingress_ts_valid);
}

void ptp_clock_synchronize_with_delay(uint64_t ingress, uint64_t egress,
				      ptp_timeinterval mean_delay, bool ingress_ts_valid)
{
	ptp_clk.current_ds.mean_delay = mean_delay;
	clock_synchronize_with_delay(ingress, egress, mean_delay, ingress_ts_valid);
}

void ptp_clock_delay(uint64_t egress, uint64_t ingress)
{
	int64_t delay;

	if (ptp_clk.timestamp.t1 == 0 || ptp_clk.timestamp.t2 == 0) {
		return;
	}

	ptp_clk.timestamp.t3 = egress;
	ptp_clk.timestamp.t4 = ingress;

	delay = ((int64_t)(ptp_clk.timestamp.t2 - ptp_clk.timestamp.t3) +
		 (int64_t)(ptp_clk.timestamp.t4 - ptp_clk.timestamp.t1)) /
		2LL;

	if (llabs(delay) > (int64_t)CONFIG_PTP_MEAN_DELAY_MAX_NS) {
		LOG_WRN_RATELIMIT("Ignoring unrealistic delay sample: %lldns (limit %dns)", delay,
				  CONFIG_PTP_MEAN_DELAY_MAX_NS);
		/* With no valid mean delay no Sync changes the rate, so a rate
		 * correction that is still applied stays. Measure the next sample at
		 * the nominal rate.
		 */
		if (ptp_clk.current_ds.mean_delay == 0) {
			clock_servo_reset();
		}
		return;
	}

	LOG_DBG("Delay %lldns", delay);
	ptp_clk.current_ds.mean_delay = clock_ns_to_timeinterval(delay);
}

int ptp_clock_pdelay(struct ptp_port *port, int64_t t1, int64_t t2, int64_t t3, int64_t t4,
		     ptp_timeinterval correction_resp, ptp_timeinterval correction_fup)
{
	int64_t correction_resp_ns;
	int64_t correction_fup_ns;
	int64_t delay_asymmetry_ns;
	int64_t turnaround;
	int64_t delay;

	if (port == NULL || t1 <= 0 || t2 <= 0 || t3 <= 0 || t4 <= 0) {
		return -EINVAL;
	}

	correction_resp_ns = correction_resp >> 16;
	correction_fup_ns = correction_fup >> 16;
	delay_asymmetry_ns = port->port_ds.delay_asymmetry >> 16;
	turnaround = t3 - t2;
	delay = ((t4 - t1) - turnaround - correction_resp_ns - correction_fup_ns -
		 delay_asymmetry_ns) /
		2LL;

	if (delay < 0 || delay > CONFIG_PTP_PEER_DELAY_MAX_NS) {
		LOG_WRN("Ignoring unrealistic peer delay sample: %lldns", delay);
		return -ERANGE;
	}

	LOG_DBG("Peer delay %lldns", delay);
	port->port_ds.mean_link_delay = clock_ns_to_timeinterval(delay);

	clock_update_neighbor_rate_ratio(port, t3 + correction_resp_ns + correction_fup_ns, t4);

	return 0;
}

sys_slist_t *ptp_clock_ports_list(void)
{
	return &ptp_clk.ports_list;
}

enum ptp_clock_type ptp_clock_type(void)
{
	return (enum ptp_clock_type)ptp_clk.default_ds.type;
}

const struct ptp_default_ds *ptp_clock_default_ds(void)
{
	return &ptp_clk.default_ds;
}

const struct ptp_parent_ds *ptp_clock_parent_ds(void)
{
	return &ptp_clk.parent_ds;
}

const struct ptp_current_ds *ptp_clock_current_ds(void)
{
	return &ptp_clk.current_ds;
}

const struct ptp_time_prop_ds *ptp_clock_time_prop_ds(void)
{
	return &ptp_clk.time_prop_ds;
}

const struct ptp_dataset *ptp_clock_ds(void)
{
	struct ptp_dataset *ds = &ptp_clk.dataset;

	ds->priority1		 = ptp_clk.default_ds.priority1;
	ds->clk_quality		 = ptp_clk.default_ds.clk_quality;
	ds->priority2		 = ptp_clk.default_ds.priority2;
	ds->steps_rm		 = 0;
	ds->sender.port_number	 = 0;
	ds->receiver.port_number = 0;
	memcpy(&ds->clk_id, &ptp_clk.default_ds.clk_id, sizeof(ptp_clk_id));
	memcpy(&ds->sender.clk_id, &ptp_clk.default_ds.clk_id, sizeof(ptp_clk_id));
	memcpy(&ds->receiver.clk_id, &ptp_clk.default_ds.clk_id, sizeof(ptp_clk_id));
	return ds;
}

const struct ptp_dataset *ptp_clock_best_foreign_ds(void)
{
	return ptp_clk.best ? &ptp_clk.best->dataset : NULL;
}

struct ptp_port *ptp_clock_port_from_iface(struct net_if *iface)
{
	struct ptp_port *port;

	SYS_SLIST_FOR_EACH_CONTAINER(&ptp_clk.ports_list, port, node) {
		if (port->iface == iface) {
			return port;
		}
	}

	return NULL;
}

void ptp_clock_pollfd_invalidate(void)
{
	bool was_valid = ptp_clk.pollfd_valid;

	ptp_clk.pollfd_valid = false;

	if (was_valid) {
		clock_notify_worker();
	}
}

void ptp_clock_signal_timeout(void)
{
	k_work_submit(&ptp_clk.timeout_work);
}

void ptp_clock_state_decision_req(void)
{
	if (ptp_clk.state_decision_event) {
		return;
	}

	ptp_clk.state_decision_event = true;
	clock_notify_worker();
}

void ptp_clock_port_add(struct ptp_port *port)
{
	ptp_clk.default_ds.n_ports++;
	sys_slist_append(&ptp_clk.ports_list, &port->node);
}

const struct ptp_foreign_tt_clock *ptp_clock_best_time_transmitter(void)
{
	return ptp_clk.best;
}

bool ptp_clock_id_eq(const ptp_clk_id *c1, const ptp_clk_id *c2)
{
	return memcmp(c1, c2, sizeof(ptp_clk_id)) == 0;
}
