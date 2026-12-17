/*
 * Copyright (c) 2026 Philipp Steiner
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <float.h>
#include <string.h>

#include <zephyr/drivers/ptp_clock.h>
#include <zephyr/kernel.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/socket.h>
#include <zephyr/ztest.h>
#include <zephyr/zvfs/eventfd.h>

#include "btca.h"
#include "clock.h"
#include "msg.h"
#include "port.h"
#include "transport.h"

static struct net_if fake_iface;
static uint8_t fake_mac[NET_ETH_ADDR_LEN] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
static struct net_linkaddr fake_linkaddr;
DEVICE_DECLARE(fake_phc);

static int fake_eventfd_create_calls;
static int fake_eventfd_write_calls;
static int fake_eventfd_last_fd;
static zvfs_eventfd_t fake_eventfd_last_value;
static int fake_work_submit_calls;
static struct k_work *fake_work_submit_last;
static int fake_ptp_clock_get_calls;
static int fake_ptp_clock_set_calls;
static int fake_ptp_clock_rate_adjust_calls;
static int fake_ptp_clock_get_ret;
static int fake_ptp_clock_get_second_ret;
static int fake_ptp_clock_set_ret;
static int fake_ptp_clock_rate_adjust_ret;
/* A rate of 0.995 times the nominal one and a limit of 1 %, in scaled ppm */
#define FAKE_SLOW_SCALED_PPM  (-5000 * PTP_CLOCK_SCALED_PPM_ONE)
#define FAKE_LIMIT_SCALED_PPM (10000 * PTP_CLOCK_SCALED_PPM_ONE)

static int64_t fake_ptp_clock_last_scaled_ppm;
static int64_t fake_ptp_clock_applied_scaled_ppm;
static int64_t fake_ptp_clock_scaled_ppm_limit;
static int fake_ptp_clock_range_ret;
static struct net_ptp_time fake_ptp_clock_time;
static struct net_ptp_time fake_ptp_clock_last_set_time;
static int port_management_error_calls;
static int port_management_process_calls;
static uint16_t last_port_management_tlv_id;

static int fake_zvfs_eventfd(unsigned int initval, int flags)
{
	ARG_UNUSED(initval);
	ARG_UNUSED(flags);

	fake_eventfd_create_calls++;
	return 17;
}

static int fake_zvfs_eventfd_write(int fd, zvfs_eventfd_t value)
{
	fake_eventfd_write_calls++;
	fake_eventfd_last_fd = fd;
	fake_eventfd_last_value = value;

	return 0;
}

static int fake_zvfs_eventfd_read(int fd, zvfs_eventfd_t *value)
{
	ARG_UNUSED(fd);

	if (value) {
		*value = 0;
	}

	return 0;
}

static int fake_k_work_submit(struct k_work *work)
{
	fake_work_submit_calls++;
	fake_work_submit_last = work;

	return 1;
}

static struct net_if *fake_net_if_get_first_by_type(const struct net_l2 *l2)
{
	ARG_UNUSED(l2);

	return &fake_iface;
}

static struct net_linkaddr *fake_net_if_get_link_addr(struct net_if *iface)
{
	ARG_UNUSED(iface);

	return &fake_linkaddr;
}

static const struct device *fake_net_eth_get_ptp_clock(struct net_if *iface)
{
	ARG_UNUSED(iface);

	return DEVICE_GET(fake_phc);
}

static int fake_ptp_clock_get(const struct device *dev, struct net_ptp_time *tm)
{
	int ret;

	ARG_UNUSED(dev);

	fake_ptp_clock_get_calls++;
	ret = fake_ptp_clock_get_calls == 2 ? fake_ptp_clock_get_second_ret
					    : fake_ptp_clock_get_ret;
	if (ret == 0 && tm != NULL) {
		*tm = fake_ptp_clock_time;
	}

	return ret;
}

static int fake_ptp_clock_set(const struct device *dev, struct net_ptp_time *tm)
{
	ARG_UNUSED(dev);

	fake_ptp_clock_set_calls++;
	if (tm) {
		fake_ptp_clock_last_set_time = *tm;
	}

	return fake_ptp_clock_set_ret;
}

static int fake_ptp_clock_adjust(const struct device *dev, int increment)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(increment);

	return 0;
}

static int fake_ptp_clock_adjust_rate(const struct device *dev, int64_t scaled_ppm)
{
	ARG_UNUSED(dev);

	fake_ptp_clock_rate_adjust_calls++;
	fake_ptp_clock_last_scaled_ppm = scaled_ppm;

	if (fake_ptp_clock_rate_adjust_ret < 0) {
		return fake_ptp_clock_rate_adjust_ret;
	}
	if ((scaled_ppm > fake_ptp_clock_scaled_ppm_limit) ||
	    (scaled_ppm < -fake_ptp_clock_scaled_ppm_limit)) {
		return fake_ptp_clock_range_ret;
	}

	fake_ptp_clock_applied_scaled_ppm = scaled_ppm;
	return 0;
}

static DEVICE_API(ptp_clock, fake_ptp_clock_api) = {
	.set = fake_ptp_clock_set,
	.get = fake_ptp_clock_get,
	.adjust = fake_ptp_clock_adjust,
	.adjust_rate = fake_ptp_clock_adjust_rate,
};

DEVICE_DEFINE(fake_phc, "fake_phc", NULL, NULL, NULL, NULL, POST_KERNEL,
	      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &fake_ptp_clock_api);

int ptp_btca_ds_cmp(const struct ptp_dataset *a, const struct ptp_dataset *b)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);

	return 0;
}

enum ptp_port_state ptp_btca_state_decision(struct ptp_port *port)
{
	ARG_UNUSED(port);

	return PTP_PS_LISTENING;
}

struct ptp_foreign_tt_clock *ptp_port_best_foreign(struct ptp_port *port)
{
	ARG_UNUSED(port);

	return NULL;
}

bool ptp_port_id_eq(const struct ptp_port_id *p1, const struct ptp_port_id *p2)
{
	return memcmp(&p1->clk_id, &p2->clk_id, sizeof(p1->clk_id)) == 0 &&
	       p1->port_number == p2->port_number;
}

enum ptp_port_state ptp_port_state(struct ptp_port *port)
{
	ARG_UNUSED(port);

	return PTP_PS_LISTENING;
}

void ptp_port_event_handle(struct ptp_port *port, enum ptp_port_event event, bool tt_diff)
{
	ARG_UNUSED(port);
	ARG_UNUSED(event);
	ARG_UNUSED(tt_diff);
}

void ptp_msg_pre_send(struct ptp_msg *msg)
{
	ARG_UNUSED(msg);
}

int ptp_msg_post_recv(struct ptp_port *port, struct ptp_msg *msg, int cnt)
{
	ARG_UNUSED(port);
	ARG_UNUSED(msg);
	ARG_UNUSED(cnt);

	return 0;
}

enum ptp_mgmt_op ptp_mgmt_action(struct ptp_msg *msg)
{
	return msg->management.action;
}

int ptp_transport_send(struct ptp_port *port, struct ptp_msg *msg, enum ptp_socket idx)
{
	ARG_UNUSED(port);
	ARG_UNUSED(msg);
	ARG_UNUSED(idx);

	return 0;
}

int ptp_transport_sendto(struct ptp_port *port, struct ptp_msg *msg, enum ptp_socket idx)
{
	ARG_UNUSED(port);
	ARG_UNUSED(msg);
	ARG_UNUSED(idx);

	return 0;
}

int ptp_port_management_resp(struct ptp_port *port, struct ptp_msg *req, struct ptp_tlv_mgmt *tlv)
{
	ARG_UNUSED(port);
	ARG_UNUSED(req);

	last_port_management_tlv_id = tlv->id;
	return 0;
}

int ptp_port_management_error(struct ptp_port *port, struct ptp_msg *msg, enum ptp_mgmt_err err)
{
	ARG_UNUSED(port);
	ARG_UNUSED(msg);
	ARG_UNUSED(err);

	port_management_error_calls++;
	return 0;
}

int ptp_port_management_msg_process(struct ptp_port *port, struct ptp_port *sender,
				    struct ptp_msg *msg, struct ptp_tlv_mgmt *tlv)
{
	ARG_UNUSED(port);
	ARG_UNUSED(sender);
	ARG_UNUSED(msg);

	port_management_process_calls++;
	last_port_management_tlv_id = tlv->id;
	return 0;
}

#define zvfs_eventfd             fake_zvfs_eventfd
#define zvfs_eventfd_write       fake_zvfs_eventfd_write
#define zvfs_eventfd_read        fake_zvfs_eventfd_read
#define k_work_submit            fake_k_work_submit
#define net_if_get_first_by_type fake_net_if_get_first_by_type
#define net_if_get_link_addr     fake_net_if_get_link_addr
#define net_eth_get_ptp_clock    fake_net_eth_get_ptp_clock
#define ptp_clock_get            fake_ptp_clock_get
#define ptp_clock_set            fake_ptp_clock_set
#include "../../../../../subsys/net/lib/ptp/clock.c"
#undef ptp_clock_set
#undef ptp_clock_get
#undef net_eth_get_ptp_clock
#undef net_if_get_link_addr
#undef net_if_get_first_by_type
#undef k_work_submit
#undef zvfs_eventfd_read
#undef zvfs_eventfd_write
#undef zvfs_eventfd

static void reset_clock_state(void)
{
	memset(&ptp_clk, 0, sizeof(ptp_clk));
	ptp_clk.phc = DEVICE_GET(fake_phc);
	precision_clock_ptp_init(&ptp_clk.precision_clock, ptp_clk.phc);
	precision_pi_init(&ptp_clk.pi, (double)CONFIG_PRECISION_TIMING_PI_KP / 1000.0,
			  (double)CONFIG_PRECISION_TIMING_PI_KI / 1000.0);
	memset(&fake_linkaddr, 0, sizeof(fake_linkaddr));
	fake_linkaddr.type = NET_LINK_ETHERNET;
	fake_linkaddr.len = NET_ETH_ADDR_LEN;
	memcpy(fake_linkaddr.addr, fake_mac, sizeof(fake_mac));
	fake_eventfd_create_calls = 0;
	fake_eventfd_write_calls = 0;
	fake_eventfd_last_fd = -1;
	fake_eventfd_last_value = 0;
	fake_work_submit_calls = 0;
	fake_work_submit_last = NULL;
	fake_ptp_clock_get_calls = 0;
	fake_ptp_clock_set_calls = 0;
	fake_ptp_clock_rate_adjust_calls = 0;
	fake_ptp_clock_get_ret = 0;
	fake_ptp_clock_get_second_ret = 0;
	fake_ptp_clock_set_ret = 0;
	fake_ptp_clock_rate_adjust_ret = 0;
	fake_ptp_clock_last_scaled_ppm = INT64_MIN;
	fake_ptp_clock_applied_scaled_ppm = 0;
	fake_ptp_clock_scaled_ppm_limit = 1000000 * PTP_CLOCK_SCALED_PPM_ONE;
	fake_ptp_clock_range_ret = -EINVAL;
	memset(&fake_ptp_clock_time, 0, sizeof(fake_ptp_clock_time));
	memset(&fake_ptp_clock_last_set_time, 0, sizeof(fake_ptp_clock_last_set_time));
	port_management_error_calls = 0;
	port_management_process_calls = 0;
	last_port_management_tlv_id = 0;
}

static void clock_wakeup_before(void *fixture)
{
	ARG_UNUSED(fixture);

	reset_clock_state();
}

ZTEST(ptp_clock_wakeup, test_clock_init_uses_configured_domain)
{
	zassert_not_null(ptp_clock_init(), "clock init failed");
	zassert_equal(ptp_clock_default_ds()->domain, CONFIG_PTP_DOMAIN_NUMBER,
		      "clock domain should match the configured domain");
}

ZTEST(ptp_clock_wakeup, test_pollfd_invalidate_is_quiet_before_init)
{
	ptp_clock_pollfd_invalidate();
	zassert_equal(fake_eventfd_write_calls, 0, "unexpected wakeup before init");
}

ZTEST(ptp_clock_wakeup, test_pollfd_invalidate_wakes_worker_after_init)
{
	zassert_not_null(ptp_clock_init(), "clock init failed");
	zassert_equal(fake_eventfd_create_calls, 1, "eventfd should be created once");

	ptp_clk.pollfd_valid = true;
	fake_eventfd_write_calls = 0;

	ptp_clock_pollfd_invalidate();

	zassert_false(ptp_clk.pollfd_valid, "pollfd cache should be invalidated");
	zassert_equal(fake_eventfd_write_calls, 1, "worker was not woken");
	zassert_equal(fake_eventfd_last_fd, 17, "unexpected eventfd target");
	zassert_equal(fake_eventfd_last_value, 1, "unexpected wakeup value");
}

ZTEST(ptp_clock_wakeup, test_timeout_wakeup_is_deferred)
{
	zassert_not_null(ptp_clock_init(), "clock init failed");
	fake_eventfd_write_calls = 0;

	ptp_clock_signal_timeout();

	zassert_equal(fake_work_submit_calls, 1, "timeout work was not submitted");
	zassert_equal(fake_work_submit_last, &ptp_clk.timeout_work, "unexpected timeout work item");
	zassert_equal(fake_eventfd_write_calls, 0,
		      "eventfd write ran in the timer callback context");

	ptp_clk.timeout_work.handler(&ptp_clk.timeout_work);

	zassert_equal(fake_eventfd_write_calls, 1, "deferred wakeup was not delivered");
	zassert_equal(fake_eventfd_last_fd, 17, "unexpected eventfd target");
	zassert_equal(fake_eventfd_last_value, 1, "unexpected wakeup value");
}

ZTEST(ptp_clock_wakeup, test_state_decision_request_wakes_only_once_per_pending_event)
{
	zassert_not_null(ptp_clock_init(), "clock init failed");

	ptp_clk.state_decision_event = false;
	fake_eventfd_write_calls = 0;

	ptp_clock_state_decision_req();
	zassert_true(ptp_clk.state_decision_event, "state decision flag not set");
	zassert_equal(fake_eventfd_write_calls, 1, "initial state decision wakeup missing");

	ptp_clock_state_decision_req();
	zassert_equal(fake_eventfd_write_calls, 1, "duplicate wakeup for pending decision");
}

ZTEST(ptp_clock_wakeup, test_delay_ignores_missing_sync_timestamps)
{
	ptp_clock_delay(1000, 2000);

	zassert_equal(ptp_clk.current_ds.mean_delay, 0, "delay should not update without sync");
	zassert_equal(ptp_clk.timestamp.t3, 0, "egress timestamp should not be stored");
	zassert_equal(ptp_clk.timestamp.t4, 0, "ingress timestamp should not be stored");
}

ZTEST(ptp_clock_wakeup, test_delay_updates_valid_mean_delay)
{
	/* A sample inside the configured limit, which can be as small as 1 ns */
	const int64_t delay = MIN(1050, (int64_t)CONFIG_PTP_MEAN_DELAY_MAX_NS);
	/* (t2 - t3) + (t4 - t1) = 2 x delay, with t2 - t3 = 500 ns */
	const uint64_t t4 = 1000 + 2 * delay - 500;

	ptp_clk.timestamp.t1 = 1000;
	ptp_clk.timestamp.t2 = 2000;

	ptp_clock_delay(1500, t4);

	zassert_equal(ptp_clk.timestamp.t3, 1500, "delay egress timestamp mismatch");
	zassert_equal(ptp_clk.timestamp.t4, t4, "delay ingress timestamp mismatch");
	zassert_equal(ptp_clk.current_ds.mean_delay, (ptp_timeinterval)delay << 16,
		      "mean delay mismatch");
}

ZTEST(ptp_clock_wakeup, test_delay_rejects_unrealistic_sample)
{
	ptp_clk.timestamp.t1 = 100;
	ptp_clk.timestamp.t2 = 200;

	ptp_clock_delay(0, 3ULL * NSEC_PER_SEC);

	zassert_equal(ptp_clk.current_ds.mean_delay, 0, "unrealistic delay should be ignored");
}

/* A timestamp one second wrong gives a delay sample of about 0.5 s; the
 * smallest one in these tests is 499999900 ns. A limit near or above it, as the
 * old 1 s bound, accepts such a sample, so the check uses a value a little
 * below it.
 */
#define ONE_SECOND_ERROR_SAMPLE_MIN_NS ((int64_t)NSEC_PER_SEC / 2 - 1000)

ZTEST(ptp_clock_wakeup, test_delay_rejects_one_second_timestamp_error)
{
	const int64_t delay = 100;
	const uint64_t dreq_tx = 1500;

	zassume_true((int64_t)CONFIG_PTP_MEAN_DELAY_MAX_NS < ONE_SECOND_ERROR_SAMPLE_MIN_NS,
		     "a 0.5 s delay sample is valid with this limit");

	ptp_clk.timestamp.t1 = 1000 - delay;
	ptp_clk.timestamp.t2 = 1000;
	ptp_clk.current_ds.mean_delay = (ptp_timeinterval)delay << 16;

	/* receiveTimestamp of the Delay_Resp one second high: sample of about +0.5 s */
	ptp_clock_delay(dreq_tx, dreq_tx + delay + NSEC_PER_SEC);
	zassert_equal(ptp_clk.current_ds.mean_delay, (ptp_timeinterval)delay << 16,
		      "a +0.5 s delay sample should be ignored");

	/* egress timestamp of the Delay_Req one second high: sample of about -0.5 s */
	ptp_clock_delay(dreq_tx + NSEC_PER_SEC, dreq_tx + delay);
	zassert_equal(ptp_clk.current_ds.mean_delay, (ptp_timeinterval)delay << 16,
		      "a -0.5 s delay sample should be ignored");
}

ZTEST(ptp_clock_wakeup, test_delay_accepts_configured_maximum_only)
{
	const int64_t max_ns = CONFIG_PTP_MEAN_DELAY_MAX_NS;

	/* t1 == t3 and t2 == t4 - 2 x max_ns: delay == ((t2 - t3) + (t4 - t1)) / 2 */
	ptp_clk.timestamp.t1 = 1000;
	ptp_clk.timestamp.t2 = 1000;

	ptp_clock_delay(1000, 1000 + 2 * max_ns);
	zassert_equal(ptp_clk.current_ds.mean_delay, (ptp_timeinterval)max_ns << 16,
		      "delay sample at the configured limit should be accepted");

	ptp_clock_delay(1000, 1000 + 2 * max_ns + 2);
	zassert_equal(ptp_clk.current_ds.mean_delay, (ptp_timeinterval)max_ns << 16,
		      "delay sample above the configured limit should be ignored");

	ptp_clock_delay(1000 + 2 * max_ns + 2, 1000);
	zassert_equal(ptp_clk.current_ds.mean_delay, (ptp_timeinterval)max_ns << 16,
		      "delay sample below the negative limit should be ignored");

	ptp_clock_delay(1000 + 2 * max_ns, 1000);
	zassert_equal(ptp_clk.current_ds.mean_delay, clock_ns_to_timeinterval(-max_ns),
		      "delay sample at the negative limit should be accepted");
}

ZTEST(ptp_clock_wakeup, test_one_second_delay_error_does_not_step_locked_clock)
{
	const uint64_t sync_rx = NSEC_PER_SEC;
	const int64_t delay = 100;
	const uint64_t dreq_tx = sync_rx + 1000;

	zassume_true((int64_t)CONFIG_PTP_MEAN_DELAY_MAX_NS < ONE_SECOND_ERROR_SAMPLE_MIN_NS,
		     "a 0.5 s delay sample is valid with this limit");

	fake_ptp_clock_time.second = 1;
	ptp_clk.current_ds.mean_delay = (ptp_timeinterval)delay << 16;
	for (int i = 0; i < SYNC_SERVO_LOCK_SAMPLES; i++) {
		ptp_clock_synchronize(sync_rx, sync_rx - delay, true);
	}
	zassert_true(ptp_clk.sync_servo_locked, "servo should lock");

	/* Without the bound, this +0.5 s sample makes the next Syncs locked outliers,
	 * the second one resets the servo, the third steps the PHC by 0.5 s, and the
	 * next valid delay sample steps it back.
	 */
	ptp_clock_delay(dreq_tx, dreq_tx + delay + NSEC_PER_SEC);
	for (int i = 0; i < SYNC_SERVO_OUTLIER_SAMPLES + 1; i++) {
		ptp_clock_synchronize(sync_rx, sync_rx - delay, true);
	}

	zassert_equal(fake_ptp_clock_set_calls, 0, "the PHC should not be stepped");
	zassert_true(ptp_clk.sync_servo_locked, "servo should stay locked");
	zassert_equal(ptp_clk.sync_servo_outlier_samples, 0, "no Sync should be an outlier");
	zassert_equal(ptp_clk.current_ds.mean_delay, (ptp_timeinterval)delay << 16,
		      "mean delay should keep the last valid sample");
}

ZTEST(ptp_clock_wakeup, test_pdelay_updates_mean_link_delay_with_corrections)
{
	struct ptp_port port = {0};

	port.port_ds.delay_asymmetry = (ptp_timeinterval)20 << 16;
	ptp_clk.current_ds.mean_delay = (ptp_timeinterval)42 << 16;

	zassert_ok(ptp_clock_pdelay(&port, 1000, 1500, 1800, 2600, (ptp_timeinterval)30 << 16,
				    (ptp_timeinterval)10 << 16),
		   "valid Pdelay sample rejected");
	zassert_equal(port.port_ds.mean_link_delay, (ptp_timeinterval)620 << 16,
		      "meanLinkDelay mismatch");
	zassert_equal(ptp_clk.current_ds.mean_delay, (ptp_timeinterval)42 << 16,
		      "Pdelay should not update currentDS mean delay");
	zassert_equal(port.neighbor_rate_ratio, 1.0, "first sample should use nominal ratio");
	zassert_false(port.neighbor_rate_ratio_valid, "first sample should not have rate ratio");
}

ZTEST(ptp_clock_wakeup, test_management_routes_pdelay_get_tlvs_to_port)
{
	struct ptp_tlv_mgmt *tlv;
	struct ptp_msg msg = {0};
	struct ptp_port port = {0};
	sys_snode_t tlv_node = {0};

	port.port_ds.id.port_number = 1;
	msg.management.action = PTP_MGMT_GET;
	msg.management.target_port_id.port_number = port.port_ds.id.port_number;
	sys_slist_init(&msg.tlvs);
	sys_slist_append(&msg.tlvs, &tlv_node);
	tlv = (struct ptp_tlv_mgmt *)msg.management.suffix;

	tlv->id = PTP_MGMT_DELAY_MECHANISM;
	(void)ptp_clock_management_msg_process(&port, &msg);
	zassert_equal(port_management_process_calls, 1, "delay mechanism GET not routed");
	zassert_equal(port_management_error_calls, 0, "delay mechanism GET reported an error");
	zassert_equal(last_port_management_tlv_id, PTP_MGMT_DELAY_MECHANISM,
		      "unexpected routed TLV");

	tlv->id = PTP_MGMT_LOG_MIN_PDELAY_REQ_INTERVAL;
	(void)ptp_clock_management_msg_process(&port, &msg);
	zassert_equal(port_management_process_calls, 2, "Pdelay interval GET not routed");
	zassert_equal(port_management_error_calls, 0, "Pdelay interval GET reported an error");
	zassert_equal(last_port_management_tlv_id, PTP_MGMT_LOG_MIN_PDELAY_REQ_INTERVAL,
		      "unexpected routed TLV");
}

ZTEST(ptp_clock_wakeup, test_pdelay_rejects_negative_and_incomplete_samples)
{
	struct ptp_port port = {0};

	port.port_ds.mean_link_delay = (ptp_timeinterval)123 << 16;

	zassert_equal(ptp_clock_pdelay(&port, 1000, 1000, 3000, 1500, 0, 0), -ERANGE,
		      "negative Pdelay sample should be rejected");
	zassert_equal(port.port_ds.mean_link_delay, (ptp_timeinterval)123 << 16,
		      "rejected sample should not update meanLinkDelay");

	zassert_equal(ptp_clock_pdelay(&port, 0, 1000, 2000, 3000, 0, 0), -EINVAL,
		      "incomplete Pdelay timestamps should be rejected");
	zassert_equal(port.port_ds.mean_link_delay, (ptp_timeinterval)123 << 16,
		      "incomplete sample should not update meanLinkDelay");
}

ZTEST(ptp_clock_wakeup, test_pdelay_accepts_configured_maximum_only)
{
	struct ptp_port port = {0};
	int64_t t4_at_limit = 2000 + 2LL * CONFIG_PTP_PEER_DELAY_MAX_NS;

	zassert_ok(ptp_clock_pdelay(&port, 1000, 1000, 2000, t4_at_limit, 0, 0),
		   "Pdelay sample at configured limit should be accepted");
	zassert_equal(port.port_ds.mean_link_delay,
		      (ptp_timeinterval)CONFIG_PTP_PEER_DELAY_MAX_NS << 16,
		      "meanLinkDelay at configured limit mismatch");

	zassert_equal(
		ptp_clock_pdelay(&port, 1000, 1000, 2000, t4_at_limit + 2, 0, 0), -ERANGE,
		"Pdelay sample above configured limit should be rejected");
	zassert_equal(port.port_ds.mean_link_delay,
		      (ptp_timeinterval)CONFIG_PTP_PEER_DELAY_MAX_NS << 16,
		      "rejected sample should preserve meanLinkDelay");
}

ZTEST(ptp_clock_wakeup, test_pdelay_updates_neighbor_rate_ratio_after_second_sample)
{
	struct ptp_port port = {0};

	zassert_ok(ptp_clock_pdelay(&port, 1000, 1100, 1200, 1600,
				    (ptp_timeinterval)100 << 16, 0),
		   "first Pdelay sample rejected");
	zassert_false(port.neighbor_rate_ratio_valid, "first sample should not have ratio");

	zassert_ok(ptp_clock_pdelay(&port, 2000, 2200, 3300, 3600,
				    (ptp_timeinterval)300 << 16, 0),
		   "second Pdelay sample rejected");
	zassert_true(port.neighbor_rate_ratio_valid, "second sample should update ratio");
	zassert_within(port.neighbor_rate_ratio, 1.15, 0.000001,
		       "neighbor rate ratio should include response corrections");
}

ZTEST(ptp_clock_wakeup, test_synchronize_uses_phc_time_when_ingress_timestamp_missing)
{
	uint64_t phc_now = 5ULL * NSEC_PER_SEC + 250;

	ptp_clk.phc = DEVICE_GET(fake_phc);
	fake_ptp_clock_time.second = 5;
	fake_ptp_clock_time.nanosecond = 250;

	ptp_clock_synchronize(1111, 900, false);

	zassert_equal(fake_ptp_clock_get_calls, 1, "PHC time should be sampled");
	zassert_equal(ptp_clk.timestamp.t1, 900, "egress timestamp mismatch");
	zassert_equal(ptp_clk.timestamp.t2, phc_now, "missing ingress should fall back to PHC");
	zassert_equal(fake_ptp_clock_rate_adjust_calls, 0, "servo should not run without delay");
}

ZTEST(ptp_clock_wakeup, test_synchronize_uses_phc_time_when_ingress_timestamp_out_of_range)
{
	uint64_t phc_now = 7ULL * NSEC_PER_SEC + 500;

	ptp_clk.phc = DEVICE_GET(fake_phc);
	fake_ptp_clock_time.second = 7;
	fake_ptp_clock_time.nanosecond = 500;

	ptp_clock_synchronize(100, 800, true);

	zassert_equal(ptp_clk.timestamp.t1, 800, "egress timestamp mismatch");
	zassert_equal(ptp_clk.timestamp.t2, phc_now, "out-of-range ingress should fall back");
}

ZTEST(ptp_clock_wakeup, test_synchronize_stops_when_phc_read_fails)
{
	ptp_clk.phc = DEVICE_GET(fake_phc);
	ptp_clk.current_ds.mean_delay = (ptp_timeinterval)100 << 16;
	ptp_clk.timestamp.t1 = 1234;
	ptp_clk.timestamp.t2 = 5678;
	fake_ptp_clock_get_ret = -EIO;

	ptp_clock_synchronize(10000, 9800, true);

	zassert_equal(fake_ptp_clock_get_calls, 1, "PHC time should be sampled once");
	zassert_equal(ptp_clk.timestamp.t1, 1234, "egress timestamp should remain unchanged");
	zassert_equal(ptp_clk.timestamp.t2, 5678, "ingress timestamp should remain unchanged");
	zassert_equal(fake_ptp_clock_set_calls, 0, "failed PHC read should not set the clock");
	zassert_equal(fake_ptp_clock_rate_adjust_calls, 0,
		      "failed PHC read should not adjust the clock");
}

ZTEST(ptp_clock_wakeup, test_pi_servo_uses_configured_gains)
{
	const int64_t offset = 1000;
	const double kp = (double)CONFIG_PRECISION_TIMING_PI_KP / 1000.0;
	const double ki = (double)CONFIG_PRECISION_TIMING_PI_KI / 1000.0;
	double correction;

	correction = precision_pi_update(&ptp_clk.pi, offset);
	zassert_within(correction, (kp + ki) * offset, 0.000001,
		       "first PI correction mismatch");

	correction = precision_pi_update(&ptp_clk.pi, offset);
	zassert_within(correction, (kp + 2.0 * ki) * offset, 0.000001,
		       "integral accumulation mismatch");
}

ZTEST(ptp_clock_wakeup, test_unrepresentable_pi_output_resets_locked_servo)
{
	const uint64_t ingress = NSEC_PER_SEC;
	const int64_t delay = 100;
	const int64_t offset = 1;

	ptp_clk.phc = DEVICE_GET(fake_phc);
	ptp_clk.current_ds.mean_delay = (ptp_timeinterval)delay << 16;
	fake_ptp_clock_time.second = 1;
	ptp_clk.sync_servo_locked = true;
	ptp_clk.sync_servo_lock_samples = SYNC_SERVO_LOCK_SAMPLES;
	precision_pi_init(&ptp_clk.pi, DBL_MAX, 0.0);

	ptp_clock_synchronize(ingress, ingress - delay - offset, true);

	zassert_equal(fake_ptp_clock_set_calls, 0,
		      "locked servo should not step on unrepresentable PI output");
	zassert_equal(fake_ptp_clock_rate_adjust_calls, 1,
		      "only the nominal-rate reset should reach the clock");
	zassert_equal(fake_ptp_clock_applied_scaled_ppm, 0,
		      "servo reset should restore nominal rate");
	zassert_equal(ptp_clk.pi.integral, 0.0, "servo integral should be cleared");
	zassert_false(ptp_clk.sync_servo_locked, "servo lock should be cleared");
}

ZTEST(ptp_clock_wakeup, test_unrepresentable_pi_output_steps_while_unlocked)
{
	const uint64_t ingress = NSEC_PER_SEC;
	const int64_t delay = 100;
	const int64_t offset = 1;

	ptp_clk.phc = DEVICE_GET(fake_phc);
	ptp_clk.current_ds.mean_delay = (ptp_timeinterval)delay << 16;
	fake_ptp_clock_time.second = 1;
	precision_pi_init(&ptp_clk.pi, DBL_MAX, 0.0);

	ptp_clock_synchronize(ingress, ingress - delay - offset, true);

	zassert_equal(fake_ptp_clock_set_calls, 1,
		      "unrepresentable PI output should step the PHC while unlocked");
	zassert_equal(fake_ptp_clock_last_set_time.second, 0, "step seconds mismatch");
	zassert_equal(fake_ptp_clock_last_set_time.nanosecond, NSEC_PER_SEC - offset,
		      "step nanoseconds mismatch");
	zassert_equal(fake_ptp_clock_rate_adjust_calls, 1,
		      "only the servo reset should reach the rate control");
	zassert_equal(fake_ptp_clock_applied_scaled_ppm, 0,
		      "step should leave the PHC at nominal rate");
	zassert_equal(ptp_clk.pi.integral, 0.0, "servo integral should be cleared");
	zassert_false(ptp_clk.sync_servo_locked, "servo should stay unlocked");
}

ZTEST(ptp_clock_wakeup, test_synchronize_applies_pi_rate_adjustment)
{
	ptp_clk.phc = DEVICE_GET(fake_phc);
	ptp_clk.current_ds.mean_delay = (ptp_timeinterval)100 << 16;
	fake_ptp_clock_time.second = 0;
	fake_ptp_clock_time.nanosecond = 10000;

	ptp_clock_synchronize(10000, 9800, true);

	zassert_equal(ptp_clk.timestamp.t1, 9800, "egress timestamp mismatch");
	zassert_equal(ptp_clk.timestamp.t2, 10000, "ingress timestamp mismatch");
	zassert_equal(ptp_clk.current_ds.offset_from_tt, (ptp_timeinterval)100 << 16,
		      "offset mismatch");
	zassert_equal(fake_ptp_clock_set_calls, 0, "small offset should not hard-step");
	zassert_equal(fake_ptp_clock_rate_adjust_calls, 1, "rate adjust should be applied");
	zassert_true(fake_ptp_clock_applied_scaled_ppm < 0, "positive offset should slow clock");
}

/* Scaled ppm the PTP clock gets from a PI output in ppb */
static int64_t scaled_ppm_for_ppb(double ppb)
{
	int64_t scaled_ppm;

	zassert_ok(precision_clock_ppb_to_scaled_ppm(ppb, &scaled_ppm));
	return scaled_ppm;
}

ZTEST(ptp_clock_wakeup, test_pi_gains_follow_sync_interval)
{
	const struct precision_clock *precision_clk =
		precision_clock_ptp_get(&ptp_clk.precision_clock);
	const double kp = (double)CONFIG_PRECISION_TIMING_PI_KP / 1000.0;
	const double ki = (double)CONFIG_PRECISION_TIMING_PI_KI / 1000.0;
	const double scale = IS_ENABLED(CONFIG_PTP_SERVO_SCALE_GAINS_BY_SYNC_INTERVAL) ? 4.0 : 1.0;
	const int64_t offset = 1000;
	double expected_ppb;

	/* A Sync interval of 0.25 s scales the gains by 4 when scaling is enabled */
	ptp_clock_sync_interval_set(-2);
	clock_adjust_rate(precision_clk, offset);

	expected_ppb = -(kp + ki) * scale * (double)offset;
	zassert_equal(fake_ptp_clock_rate_adjust_calls, 1, "rate adjust should be applied");
	zassert_within(fake_ptp_clock_last_scaled_ppm, scaled_ppm_for_ppb(expected_ppb), 7,
		       "rate does not follow the Sync interval setting");
}

ZTEST(ptp_clock_wakeup, test_pi_gains_follow_elapsed_time_after_lost_sync)
{
	const struct precision_clock *precision_clk =
		precision_clock_ptp_get(&ptp_clk.precision_clock);
	struct precision_pi reference;
	double expected_ppb;

	if (!IS_ENABLED(CONFIG_PTP_SERVO_SCALE_GAINS_BY_SYNC_INTERVAL)) {
		ztest_test_skip();
	}

	precision_pi_init(&reference, (double)CONFIG_PRECISION_TIMING_PI_KP / 1000.0,
			  (double)CONFIG_PRECISION_TIMING_PI_KI / 1000.0);
	ptp_clock_sync_interval_set(-2);

	/* First sample: no previous one, the advertised 0.25 s is used */
	ptp_clk.timestamp.t1 = 10ULL * NSEC_PER_SEC;
	clock_adjust_rate(precision_clk, 1000);
	(void)precision_pi_update_interval(&reference, -1000.0, 0.25);

	/* One Sync lost: 0.5 s since the previous sample */
	ptp_clk.timestamp.t1 = 10ULL * NSEC_PER_SEC + 500ULL * NSEC_PER_MSEC;
	clock_adjust_rate(precision_clk, 1000);
	expected_ppb = precision_pi_update_interval(&reference, -1000.0, 0.5);

	zassert_equal(fake_ptp_clock_rate_adjust_calls, 2, "both samples should adjust the rate");
	zassert_equal(fake_ptp_clock_last_scaled_ppm, scaled_ppm_for_ppb(expected_ppb),
		      "gains not scaled by the elapsed time");
}

ZTEST(ptp_clock_wakeup, test_pi_gains_use_advertised_interval_after_long_gap)
{
	const struct precision_clock *precision_clk =
		precision_clock_ptp_get(&ptp_clk.precision_clock);
	struct precision_pi reference;
	double expected_ppb;

	if (!IS_ENABLED(CONFIG_PTP_SERVO_SCALE_GAINS_BY_SYNC_INTERVAL)) {
		ztest_test_skip();
	}

	precision_pi_init(&reference, (double)CONFIG_PRECISION_TIMING_PI_KP / 1000.0,
			  (double)CONFIG_PRECISION_TIMING_PI_KI / 1000.0);
	ptp_clock_sync_interval_set(-2);

	ptp_clk.timestamp.t1 = 10ULL * NSEC_PER_SEC;
	clock_adjust_rate(precision_clk, 1000);
	(void)precision_pi_update_interval(&reference, -1000.0, 0.25);

	/* 5 s without a sample, more than 16 advertised intervals */
	ptp_clk.timestamp.t1 = 15ULL * NSEC_PER_SEC;
	clock_adjust_rate(precision_clk, 1000);
	expected_ppb = precision_pi_update_interval(&reference, -1000.0, 0.25);

	zassert_equal(fake_ptp_clock_last_scaled_ppm, scaled_ppm_for_ppb(expected_ppb),
		      "a long gap should fall back to the advertised interval");
}

ZTEST(ptp_clock_wakeup, test_pi_gains_limited_for_close_samples)
{
	const struct precision_clock *precision_clk =
		precision_clock_ptp_get(&ptp_clk.precision_clock);
	struct precision_pi reference;
	double expected_ppb;

	if (!IS_ENABLED(CONFIG_PTP_SERVO_SCALE_GAINS_BY_SYNC_INTERVAL)) {
		ztest_test_skip();
	}

	precision_pi_init(&reference, (double)CONFIG_PRECISION_TIMING_PI_KP / 1000.0,
			  (double)CONFIG_PRECISION_TIMING_PI_KI / 1000.0);
	ptp_clock_sync_interval_set(-2);

	ptp_clk.timestamp.t1 = 10ULL * NSEC_PER_SEC;
	clock_adjust_rate(precision_clk, 1000);
	(void)precision_pi_update_interval(&reference, -1000.0, 0.25);

	/* 5 us later: the gains are scaled for 2^-10 s, not for 5 us */
	ptp_clk.timestamp.t1 = 10ULL * NSEC_PER_SEC + 5ULL * NSEC_PER_USEC;
	clock_adjust_rate(precision_clk, 1000);
	expected_ppb = precision_pi_update_interval(&reference, -1000.0, 1.0 / 1024.0);

	zassert_equal(fake_ptp_clock_rate_adjust_calls, 2, "both samples should adjust the rate");
	zassert_equal(fake_ptp_clock_last_scaled_ppm, scaled_ppm_for_ppb(expected_ppb),
		      "close samples should be scaled for the shortest Sync interval");
}

ZTEST(ptp_clock_wakeup, test_pi_gains_use_limited_advertised_interval)
{
	const struct precision_clock *precision_clk =
		precision_clock_ptp_get(&ptp_clk.precision_clock);
	struct precision_pi reference;
	double expected_ppb;

	if (!IS_ENABLED(CONFIG_PTP_SERVO_SCALE_GAINS_BY_SYNC_INTERVAL)) {
		ztest_test_skip();
	}

	precision_pi_init(&reference, (double)CONFIG_PRECISION_TIMING_PI_KP / 1000.0,
			  (double)CONFIG_PRECISION_TIMING_PI_KI / 1000.0);

	/* A management SET can give an interval far below that of any Sync */
	ptp_clock_sync_interval_set(-63);
	ptp_clk.timestamp.t1 = 10ULL * NSEC_PER_SEC;
	clock_adjust_rate(precision_clk, 1000);
	expected_ppb = precision_pi_update_interval(&reference, -1000.0, 1.0 / 1024.0);

	zassert_equal(fake_ptp_clock_rate_adjust_calls, 1, "the sample should adjust the rate");
	zassert_equal(fake_ptp_clock_last_scaled_ppm, scaled_ppm_for_ppb(expected_ppb),
		      "the advertised interval should be limited to 2^-10 s");
}

static void set_e2e_path_samples(void)
{
	ptp_clk.sync_servo_last_t1 = 123U;
	ptp_clk.timestamp.t1 = 1000;
	ptp_clk.timestamp.t2 = 1100;
	ptp_clk.timestamp.t3 = 1200;
	ptp_clk.timestamp.t4 = 1300;
	ptp_clk.current_ds.mean_delay = (ptp_timeinterval)100 << 16;
}

static void assert_e2e_path_samples_cleared(const char *change)
{
	zassert_equal(ptp_clk.sync_servo_last_t1, 0U, "%s: forget the last Sync origin", change);
	zassert_equal(ptp_clk.timestamp.t1, 0, "%s: forget t1", change);
	zassert_equal(ptp_clk.timestamp.t2, 0, "%s: forget t2", change);
	zassert_equal(ptp_clk.timestamp.t3, 0, "%s: forget t3", change);
	zassert_equal(ptp_clk.timestamp.t4, 0, "%s: forget t4", change);
	zassert_equal(ptp_clk.current_ds.mean_delay, 0, "%s: forget the mean delay", change);
}

ZTEST(ptp_clock_wakeup, test_time_transmitter_change_forgets_last_sample)
{
	struct ptp_foreign_tt_clock first = {0};
	struct ptp_foreign_tt_clock first_other_port = {0};
	struct ptp_foreign_tt_clock second = {0};

	first.dataset.sender.port_number = 1;
	first.dataset.receiver.port_number = 1;
	first_other_port.dataset.sender.port_number = 1;
	first_other_port.dataset.receiver.port_number = 2;
	second.dataset.sender.port_number = 2;
	second.dataset.receiver.port_number = 1;

	clock_selected_tt_update(&first, false);
	set_e2e_path_samples();

	clock_selected_tt_update(&first, false);
	zassert_equal(ptp_clk.sync_servo_last_t1, 123U, "same path: keep the sample");
	zassert_equal(ptp_clk.timestamp.t1, 1000, "same path: keep t1");
	zassert_equal(ptp_clk.timestamp.t4, 1300, "same path: keep t4");
	zassert_equal(ptp_clk.current_ds.mean_delay, (ptp_timeinterval)100 << 16,
		      "same path: keep the mean delay");

	clock_selected_tt_update(&first_other_port, false);
	assert_e2e_path_samples_cleared("same time transmitter on another receiver port");

	set_e2e_path_samples();
	clock_selected_tt_update(&second, false);
	assert_e2e_path_samples_cleared("new time transmitter");
}

ZTEST(ptp_clock_wakeup, test_time_transmitter_change_waits_for_new_delay)
{
	struct ptp_foreign_tt_clock first = {0};
	struct ptp_foreign_tt_clock second = {0};
	struct ptp_foreign_tt_clock third = {0};
	const uint64_t sync_rx = 10ULL * NSEC_PER_SEC;
	const uint64_t dreq_tx = sync_rx + 1000;
	/* The time transmitters are aligned in time. The path of the second one is
	 * inside the limit, the path of the third one is above it.
	 */
	const int64_t first_delay = 100;
	const int64_t second_delay = MIN(200, (int64_t)CONFIG_PTP_MEAN_DELAY_MAX_NS);
	const int64_t long_delay = (int64_t)CONFIG_PTP_MEAN_DELAY_MAX_NS + 1000;
	int rate_calls;

	first.dataset.sender.port_number = 1;
	second.dataset.sender.port_number = 2;
	third.dataset.sender.port_number = 3;
	fake_ptp_clock_time.second = 10;

	clock_selected_tt_update(&first, false);
	ptp_clk.current_ds.mean_delay = (ptp_timeinterval)first_delay << 16;
	for (int i = 0; i < SYNC_SERVO_LOCK_SAMPLES; i++) {
		ptp_clock_synchronize(sync_rx, sync_rx - first_delay, true);
	}
	zassert_true(ptp_clk.sync_servo_locked, "servo should lock");
	rate_calls = fake_ptp_clock_rate_adjust_calls;

	/* A path inside the limit. A Delay_Resp before the first Sync of the new
	 * time transmitter would pair with the old Sync timestamps.
	 */
	clock_selected_tt_update(&second, false);
	zassert_equal(fake_ptp_clock_rate_adjust_calls, rate_calls + 1,
		      "the servo should start again at the change");
	zassert_equal(fake_ptp_clock_applied_scaled_ppm, 0, "nominal rate after the change");
	zassert_false(ptp_clk.sync_servo_locked, "the servo should acquire the new path");
	rate_calls = fake_ptp_clock_rate_adjust_calls;
	ptp_clock_delay(dreq_tx, dreq_tx + second_delay);
	zassert_equal(ptp_clk.current_ds.mean_delay, 0,
		      "a Delay_Resp before the first new Sync should be ignored");
	ptp_clock_synchronize(sync_rx, sync_rx - second_delay, true);
	zassert_equal(fake_ptp_clock_rate_adjust_calls, rate_calls,
		      "no rate change before the first delay of the new path");
	ptp_clock_delay(dreq_tx, dreq_tx + second_delay);
	zassert_equal(ptp_clk.current_ds.mean_delay, (ptp_timeinterval)second_delay << 16,
		      "the delay of the new path should be used");
	ptp_clock_synchronize(sync_rx, sync_rx - second_delay, true);
	zassert_equal(fake_ptp_clock_rate_adjust_calls, rate_calls + 1,
		      "the new path should discipline the PHC");
	zassert_equal(ptp_clk.current_ds.offset_from_tt, 0,
		      "aligned time transmitters: no offset with the new delay");
	rate_calls = fake_ptp_clock_rate_adjust_calls;

	/* A path above the limit. With the old delay, the offset of these Syncs is
	 * the difference of the two paths: the servo would correct the rate with
	 * it or, above the step threshold, step the PHC by it.
	 */
	clock_selected_tt_update(&third, false);
	zassert_equal(fake_ptp_clock_applied_scaled_ppm, 0, "nominal rate after the change");
	rate_calls = fake_ptp_clock_rate_adjust_calls;
	ptp_clock_synchronize(sync_rx, sync_rx - long_delay, true);
	zassert_equal(fake_ptp_clock_rate_adjust_calls, rate_calls,
		      "no rate change before the first delay of the new path");
	ptp_clock_delay(dreq_tx, dreq_tx + long_delay);
	/* The rejected sample leaves no mean delay: the servo starts again */
	zassert_equal(fake_ptp_clock_rate_adjust_calls, rate_calls + 1,
		      "a rejected sample with no mean delay should restart the servo");
	zassert_equal(fake_ptp_clock_applied_scaled_ppm, 0, "nominal rate after the rejection");
	rate_calls = fake_ptp_clock_rate_adjust_calls;
	for (int i = 0; i < SYNC_SERVO_OUTLIER_SAMPLES + 1; i++) {
		ptp_clock_synchronize(sync_rx, sync_rx - long_delay, true);
	}

	zassert_equal(fake_ptp_clock_set_calls, 0, "the PHC should not be stepped");
	zassert_equal(fake_ptp_clock_rate_adjust_calls, rate_calls,
		      "no rate change without a valid delay of the new path");
	zassert_equal(ptp_clk.current_ds.mean_delay, 0, "the new path has no valid delay");
}

ZTEST(ptp_clock_wakeup, test_time_transmitter_change_restarts_servo_at_nominal_rate)
{
	struct ptp_foreign_tt_clock first = {0};
	struct ptp_foreign_tt_clock second = {0};
	/* The servo is not locked and corrects an offset of +50 ms when the time
	 * transmitter changes. The new path is 100 us, and the Delay_Req leaves 700 ms after
	 * the Sync. The PHC measures these 700 ms at its applied rate: with the
	 * rate correction of the previous path (-4 % with the default PI gains of
	 * this suite), the delay sample would be wrong by half of 4 % of 700 ms (14 ms).
	 */
	const int64_t offset = 50LL * NSEC_PER_MSEC;
	const int64_t first_delay = 100;
	const int64_t new_delay = MIN(100LL * NSEC_PER_USEC, (int64_t)CONFIG_PTP_MEAN_DELAY_MAX_NS);
	const int64_t dreq_gap = 700LL * NSEC_PER_MSEC;
	const uint64_t sync_rx = 10ULL * NSEC_PER_SEC;
	const uint64_t sync_tx = sync_rx - new_delay;
	uint64_t dreq_tx;

	first.dataset.sender.port_number = 1;
	second.dataset.sender.port_number = 2;
	fake_ptp_clock_time.second = 10;

	clock_selected_tt_update(&first, false);
	ptp_clk.current_ds.mean_delay = (ptp_timeinterval)first_delay << 16;
	ptp_clock_synchronize(sync_rx, sync_rx - first_delay - offset, true);
	zassert_true(fake_ptp_clock_applied_scaled_ppm < 0, "the servo should slow the PHC");
	zassert_false(ptp_clk.sync_servo_locked, "the servo should not be locked");

	clock_selected_tt_update(&second, false);

	/* The time transmitters are aligned, and so is the PHC */
	ptp_clock_synchronize(sync_rx, sync_tx, true);
	dreq_tx = sync_rx + dreq_gap +
		  (int64_t)((double)dreq_gap * (double)fake_ptp_clock_applied_scaled_ppm /
			    (double)PTP_CLOCK_SCALED_PPM_ONE / 1e6);
	ptp_clock_delay(dreq_tx, sync_rx + dreq_gap + new_delay);

	zassert_equal(ptp_clk.current_ds.mean_delay, (ptp_timeinterval)new_delay << 16,
		      "the first delay sample of the new path should be valid");
	zassert_equal(fake_ptp_clock_set_calls, 0, "the PHC should not be stepped");
	zassert_equal(fake_ptp_clock_applied_scaled_ppm, 0, "nominal rate after the change");
	zassert_equal(ptp_clk.pi.integral, 0.0, "the servo should start again");
}

/* Lock the servo with offsets of +1 ms and return the rate that it has learned */
static int64_t lock_servo_with_learned_rate(uint64_t sync_rx)
{
	const int64_t delay = 100;
	int64_t learned_rate;

	ptp_clk.current_ds.mean_delay = (ptp_timeinterval)delay << 16;
	for (int i = 0; i < SYNC_SERVO_LOCK_SAMPLES; i++) {
		ptp_clock_synchronize(sync_rx, sync_rx - delay - NSEC_PER_MSEC, true);
	}

	learned_rate = scaled_ppm_for_ppb(ptp_clk.pi.integral);
	zassert_true(ptp_clk.sync_servo_locked, "the servo should lock");
	zassert_true(learned_rate < 0, "the servo should learn a slower rate");
	zassert_true(fake_ptp_clock_applied_scaled_ppm < learned_rate,
		     "the rate should also correct the last offset");

	return learned_rate;
}

ZTEST(ptp_clock_wakeup, test_time_transmitter_change_keeps_learned_rate)
{
	struct ptp_foreign_tt_clock first = {0};
	struct ptp_foreign_tt_clock second = {0};
	const int64_t new_delay = MIN(200, (int64_t)CONFIG_PTP_MEAN_DELAY_MAX_NS);
	const int64_t dreq_gap = 700LL * NSEC_PER_MSEC;
	const uint64_t sync_rx = 10ULL * NSEC_PER_SEC;
	uint64_t dreq_tx;
	int64_t learned_rate;
	int rate_calls;

	first.dataset.sender.port_number = 1;
	second.dataset.sender.port_number = 2;
	fake_ptp_clock_time.second = 10;

	clock_selected_tt_update(&first, false);
	learned_rate = lock_servo_with_learned_rate(sync_rx);

	clock_selected_tt_update(&second, false);
	zassert_equal(fake_ptp_clock_applied_scaled_ppm, learned_rate,
		      "only the learned rate should stay after the change");
	zassert_equal(scaled_ppm_for_ppb(ptp_clk.pi.integral), learned_rate,
		      "the servo should keep what it learned");
	zassert_false(ptp_clk.sync_servo_locked, "the servo should acquire the new path");
	zassert_equal(ptp_clk.sync_servo_lock_samples, 0, "the lock count should start again");
	zassert_equal(ptp_clk.sync_servo_last_t1, 0, "the last origin time should be forgotten");
	zassert_equal(ptp_clk.current_ds.mean_delay, 0, "the mean delay should be forgotten");

	/* The time transmitters are aligned, and the learned rate is the error of
	 * the local clock: only a different rate makes the PHC measure the time to
	 * the Delay_Req wrong.
	 */
	ptp_clock_synchronize(sync_rx, sync_rx - new_delay, true);
	dreq_tx = sync_rx + dreq_gap +
		  (int64_t)((double)dreq_gap *
			    (double)(fake_ptp_clock_applied_scaled_ppm - learned_rate) /
			    (double)PTP_CLOCK_SCALED_PPM_ONE / 1e6);
	ptp_clock_delay(dreq_tx, sync_rx + dreq_gap + new_delay);
	zassert_equal(ptp_clk.current_ds.mean_delay, (ptp_timeinterval)new_delay << 16,
		      "the first delay sample of the new path should be valid");
	ptp_clock_synchronize(sync_rx, sync_rx - new_delay, true);
	zassert_equal(fake_ptp_clock_applied_scaled_ppm, learned_rate,
		      "no offset: the learned rate should stay");

	/* The same time transmitter after a loss, or after a fault of the port */
	learned_rate = lock_servo_with_learned_rate(sync_rx);
	clock_selected_tt_update(&second, true);
	zassert_equal(fake_ptp_clock_applied_scaled_ppm, learned_rate,
		      "only the learned rate should stay after the return");
	zassert_false(ptp_clk.sync_servo_locked, "the servo should acquire the path again");

	/* With P2P, the first Sync of the new path already disciplines the PHC */
	learned_rate = lock_servo_with_learned_rate(sync_rx);
	clock_selected_tt_update(&first, false);
	rate_calls = fake_ptp_clock_rate_adjust_calls;
	ptp_clock_synchronize_with_delay(sync_rx, sync_rx - new_delay,
					 (ptp_timeinterval)new_delay << 16, true);
	zassert_equal(fake_ptp_clock_rate_adjust_calls, rate_calls + 1,
		      "the first Sync should discipline the PHC with P2P");
	zassert_equal(fake_ptp_clock_applied_scaled_ppm, learned_rate,
		      "no offset: the learned rate should stay with P2P");
	zassert_equal(fake_ptp_clock_set_calls, 0, "the PHC should not be stepped");
}

/* One wrong timestamp gives an offset of +50 ms, which the locked servo accepts.
 * The servo stays locked, but its integral term now also holds a part of the
 * correction of this offset, which is not an error of the local clock.
 */
static void check_path_change_after_large_offset(const struct ptp_foreign_tt_clock *next,
						 bool receiver_entered)
{
	const int64_t offset = 50LL * NSEC_PER_MSEC;
	const int64_t old_delay = 100;
	const int64_t new_delay = MIN(100LL * NSEC_PER_USEC, (int64_t)CONFIG_PTP_MEAN_DELAY_MAX_NS);
	const int64_t dreq_gap = 500LL * NSEC_PER_MSEC;
	const uint64_t sync_rx = 10ULL * NSEC_PER_SEC;
	uint64_t dreq_tx;

	BUILD_ASSERT(50LL * NSEC_PER_MSEC > SYNC_SERVO_LOCK_OFFSET_NS &&
		     50LL * NSEC_PER_MSEC < SYNC_SERVO_OUTLIER_NS);

	ptp_clk.current_ds.mean_delay = (ptp_timeinterval)old_delay << 16;
	for (int i = 0; i < SYNC_SERVO_LOCK_SAMPLES; i++) {
		ptp_clock_synchronize(sync_rx, sync_rx - old_delay, true);
	}
	ptp_clock_synchronize(sync_rx, sync_rx - old_delay - offset, true);
	zassert_true(ptp_clk.sync_servo_locked, "the servo should stay locked");
	zassert_true(ptp_clk.pi.integral < 0.0, "the integral term should hold a correction");

	clock_selected_tt_update(next, receiver_entered);
	zassert_equal(fake_ptp_clock_applied_scaled_ppm, 0, "nominal rate after the change");
	zassert_equal(ptp_clk.pi.integral, 0.0, "the correction should be forgotten");

	/* The PHC measures the time to the Delay_Req at its applied rate */
	ptp_clock_synchronize(sync_rx, sync_rx - new_delay, true);
	dreq_tx = sync_rx + dreq_gap +
		  (int64_t)((double)dreq_gap * (double)fake_ptp_clock_applied_scaled_ppm /
			    (double)PTP_CLOCK_SCALED_PPM_ONE / 1e6);
	ptp_clock_delay(dreq_tx, sync_rx + dreq_gap + new_delay);
	zassert_equal(ptp_clk.current_ds.mean_delay, (ptp_timeinterval)new_delay << 16,
		      "the first delay sample of the new path should be valid");
	zassert_equal(fake_ptp_clock_set_calls, 0, "the PHC should not be stepped");
}

ZTEST(ptp_clock_wakeup, test_path_change_after_large_offset_drops_rate_correction)
{
	struct ptp_foreign_tt_clock first = {0};
	struct ptp_foreign_tt_clock second = {0};

	first.dataset.sender.port_number = 1;
	second.dataset.sender.port_number = 2;
	fake_ptp_clock_time.second = 10;
	clock_selected_tt_update(&first, false);

	/* Another time transmitter, then the same one after a loss */
	check_path_change_after_large_offset(&second, false);
	check_path_change_after_large_offset(&second, true);
}

ZTEST(ptp_clock_wakeup, test_learned_rate_that_does_not_fit_is_dropped)
{
	struct ptp_foreign_tt_clock first = {0};
	struct ptp_foreign_tt_clock second = {0};
	const int64_t long_delay = (int64_t)CONFIG_PTP_MEAN_DELAY_MAX_NS + 1000;
	const uint64_t sync_rx = 10ULL * NSEC_PER_SEC;
	const uint64_t dreq_tx = sync_rx + 1000;

	first.dataset.sender.port_number = 1;
	second.dataset.sender.port_number = 2;
	fake_ptp_clock_time.second = 10;

	/* The first delay sample of the new path is rejected */
	clock_selected_tt_update(&first, false);
	(void)lock_servo_with_learned_rate(sync_rx);
	clock_selected_tt_update(&second, false);
	zassert_true(fake_ptp_clock_applied_scaled_ppm < 0, "the learned rate should stay");
	ptp_clock_synchronize(sync_rx, sync_rx - long_delay, true);
	ptp_clock_delay(dreq_tx, dreq_tx + long_delay);
	zassert_equal(ptp_clk.current_ds.mean_delay, 0, "the sample should be rejected");
	zassert_equal(fake_ptp_clock_applied_scaled_ppm, 0, "nominal rate after the rejection");
	zassert_equal(ptp_clk.pi.integral, 0.0, "the learned rate should be forgotten");

	/* The PHC does not accept the learned rate */
	(void)lock_servo_with_learned_rate(sync_rx);
	fake_ptp_clock_scaled_ppm_limit = 1;
	clock_selected_tt_update(&first, false);
	zassert_equal(fake_ptp_clock_applied_scaled_ppm, 0, "nominal rate after the failure");
	zassert_equal(ptp_clk.pi.integral, 0.0, "the learned rate should be forgotten");
	zassert_false(ptp_clk.sync_servo_locked, "the servo should acquire the new path");
}

ZTEST(ptp_clock_wakeup, test_rejected_sample_without_mean_delay_restarts_servo)
{
	const uint64_t sync_rx = 10ULL * NSEC_PER_SEC;
	const uint64_t dreq_tx = sync_rx + NSEC_PER_MSEC;
	const int64_t delay = 100;
	const int64_t offset = 50LL * NSEC_PER_MSEC;
	const int64_t sync_path = delay + offset;
	const int64_t long_delay = (int64_t)CONFIG_PTP_MEAN_DELAY_MAX_NS + 1000;

	fake_ptp_clock_time.second = 10;
	ptp_clk.current_ds.mean_delay = (ptp_timeinterval)delay << 16;
	ptp_clock_synchronize(sync_rx, sync_rx - sync_path, true);
	zassert_true(fake_ptp_clock_applied_scaled_ppm < 0, "the servo should slow the PHC");

	/* A valid sample of 0 ns also leaves no mean delay, and the servo keeps
	 * its rate correction.
	 */
	ptp_clock_delay(dreq_tx, dreq_tx - sync_path);
	zassert_equal(ptp_clk.current_ds.mean_delay, 0, "the sample should be 0 ns");
	zassert_true(fake_ptp_clock_applied_scaled_ppm < 0, "no Sync changes the rate");

	ptp_clock_delay(dreq_tx, dreq_tx - sync_path + 2 * long_delay);
	zassert_equal(ptp_clk.current_ds.mean_delay, 0, "the sample should be rejected");
	zassert_equal(fake_ptp_clock_applied_scaled_ppm, 0, "nominal rate after the rejection");
	zassert_equal(ptp_clk.pi.integral, 0.0, "the servo should start again");
}

ZTEST(ptp_clock_wakeup, test_synchronize_resets_locked_servo_after_rate_adjust_failure)
{
	ptp_clk.phc = DEVICE_GET(fake_phc);
	ptp_clk.current_ds.mean_delay = (ptp_timeinterval)100 << 16;
	fake_ptp_clock_time.second = 0;
	fake_ptp_clock_time.nanosecond = 10000;
	ptp_clk.sync_servo_locked = true;
	ptp_clk.sync_servo_lock_samples = SYNC_SERVO_LOCK_SAMPLES;
	fake_ptp_clock_rate_adjust_ret = -EIO;

	ptp_clock_synchronize(10000, 9800, true);

	zassert_equal(fake_ptp_clock_rate_adjust_calls, 2,
		      "failed adjustment should be followed by servo reset");
	zassert_equal(fake_ptp_clock_last_scaled_ppm, 0,
		      "servo reset should request nominal rate");
	zassert_equal(ptp_clk.pi.integral, 0.0, "servo integral should be cleared");
	zassert_false(ptp_clk.sync_servo_locked, "servo lock should be cleared");
	zassert_equal(fake_ptp_clock_set_calls, 0,
		      "locked servo should not step on a failed rate adjustment");
}

ZTEST(ptp_clock_wakeup, test_synchronize_steps_while_unlocked_after_rate_adjust_failure)
{
	const uint64_t ingress = NSEC_PER_SEC;
	const int64_t delay = 100;
	const int64_t offset = 50LL * NSEC_PER_MSEC;

	/* Below the 100 ms fast path: a strict PHC must reject the PI request. */
	ptp_clk.phc = DEVICE_GET(fake_phc);
	ptp_clk.current_ds.mean_delay = (ptp_timeinterval)delay << 16;
	fake_ptp_clock_time.second = 1;
	zassert_ok(fake_ptp_clock_adjust_rate(DEVICE_GET(fake_phc), FAKE_SLOW_SCALED_PPM));
	fake_ptp_clock_rate_adjust_calls = 0;
	fake_ptp_clock_scaled_ppm_limit = FAKE_LIMIT_SCALED_PPM;

	ptp_clock_synchronize(ingress, ingress - delay - offset, true);

	zassert_equal(fake_ptp_clock_set_calls, 1,
		      "rejected rate request should step the PHC while unlocked");
	zassert_equal(fake_ptp_clock_last_set_time.second, 0, "step seconds mismatch");
	zassert_equal(fake_ptp_clock_last_set_time.nanosecond,
		      NSEC_PER_SEC - offset, "step nanoseconds mismatch");
	zassert_equal(fake_ptp_clock_rate_adjust_calls, 2,
		      "failed adjustment followed by nominal rate on step");
	zassert_equal(fake_ptp_clock_applied_scaled_ppm, 0,
		      "step should leave the PHC at nominal rate");
	zassert_equal(ptp_clk.pi.integral, 0.0, "servo integral should be cleared");
	zassert_false(ptp_clk.sync_servo_locked, "servo should stay unlocked");

	/* Feed Sync samples from the corrected PHC time; keep its rate limit. */
	fake_ptp_clock_time = fake_ptp_clock_last_set_time;
	for (int i = 0; i < SYNC_SERVO_LOCK_SAMPLES; i++) {
		uint64_t corrected_ingress = NSEC_PER_SEC - offset;

		ptp_clock_synchronize_with_delay(corrected_ingress, corrected_ingress - delay,
						 (ptp_timeinterval)delay << 16, true);
	}

	zassert_equal(fake_ptp_clock_set_calls, 1,
		      "acquisition after the step should not step again");
	zassert_true(ptp_clk.sync_servo_locked, "servo should reacquire after the step");
	zassert_equal(fake_ptp_clock_applied_scaled_ppm, 0,
		      "zero-offset acquisition should retain nominal rate");
}

ZTEST(ptp_clock_wakeup, test_synchronize_does_not_step_after_hardware_rate_error)
{
	const int errors[] = {-EIO, -ETIMEDOUT};
	const uint64_t ingress = NSEC_PER_SEC;
	const int64_t delay = 100;
	const int64_t offset = 100;

	for (size_t i = 0; i < ARRAY_SIZE(errors); i++) {
		for (int locked = 0; locked <= 1; locked++) {
			reset_clock_state();
			fake_ptp_clock_time.second = 1;
			zassert_ok(fake_ptp_clock_adjust_rate(DEVICE_GET(fake_phc),
							      FAKE_SLOW_SCALED_PPM));
			fake_ptp_clock_rate_adjust_ret = errors[i];
			ptp_clk.sync_servo_locked = locked;
			ptp_clk.sync_servo_lock_samples = 2;

			ptp_clock_synchronize_with_delay(ingress, ingress - delay - offset,
							 (ptp_timeinterval)delay << 16, true);

			zassert_equal(fake_ptp_clock_set_calls, 0,
				      "hardware rate error must not step the PHC");
			zassert_equal(fake_ptp_clock_get_calls, 1,
				      "hardware rate error must not enter the step path");
			zassert_equal(ptp_clk.pi.integral, 0.0, "failed sample must reset PI");
			zassert_equal(ptp_clk.sync_servo_lock_samples, 0);
			zassert_false(ptp_clk.sync_servo_locked);
			zassert_equal(fake_ptp_clock_last_scaled_ppm, 0,
				      "reset should attempt nominal rate");
			zassert_equal(fake_ptp_clock_applied_scaled_ppm, FAKE_SLOW_SCALED_PPM,
				      "failed nominal reset must not change the applied rate");
		}
	}
}

ZTEST(ptp_clock_wakeup, test_synchronize_rate_rejection_respects_lock_state)
{
	const int errors[] = {-EINVAL, -ERANGE, -ENOTSUP};
	const int64_t offsets[] = {50LL * NSEC_PER_MSEC, -50LL * NSEC_PER_MSEC};
	const uint64_t ingress = NSEC_PER_SEC;
	const int64_t delay = 100;

	for (size_t i = 0; i < ARRAY_SIZE(errors); i++) {
		for (size_t j = 0; j < ARRAY_SIZE(offsets); j++) {
			for (int locked = 0; locked <= 1; locked++) {
				reset_clock_state();
				fake_ptp_clock_time.second = 1;
				zassert_ok(fake_ptp_clock_adjust_rate(DEVICE_GET(fake_phc),
								      FAKE_SLOW_SCALED_PPM));
				fake_ptp_clock_scaled_ppm_limit = FAKE_LIMIT_SCALED_PPM;
				fake_ptp_clock_range_ret = errors[i];
				ptp_clk.sync_servo_locked = locked;

				ptp_clock_synchronize_with_delay(
					ingress, ingress - delay - offsets[j],
					(ptp_timeinterval)delay << 16, true);

				zassert_equal(fake_ptp_clock_set_calls, locked ? 0 : 1,
					      "only unlocked rate rejection should step");
				if (!locked) {
					uint64_t target = NSEC_PER_SEC - offsets[j];

					zassert_equal(fake_ptp_clock_last_set_time.second,
						      target / NSEC_PER_SEC);
					zassert_equal(fake_ptp_clock_last_set_time.nanosecond,
						      target % NSEC_PER_SEC);
				}
				zassert_equal(fake_ptp_clock_applied_scaled_ppm, 0,
					      "rate rejection should restore nominal rate");
				zassert_equal(ptp_clk.pi.integral, 0.0);
				zassert_false(ptp_clk.sync_servo_locked);
			}
		}
	}
}

static void check_rate_rejection_step_failure(uint64_t ingress, int64_t offset)
{
	const int64_t delay = 100;

	zassert_ok(fake_ptp_clock_adjust_rate(DEVICE_GET(fake_phc), FAKE_SLOW_SCALED_PPM));
	fake_ptp_clock_scaled_ppm_limit = FAKE_LIMIT_SCALED_PPM;
	ptp_clk.sync_servo_lock_samples = 2;

	for (int i = 0; i < 2; i++) {
		fake_ptp_clock_get_calls = 0;
		ptp_clock_synchronize_with_delay(ingress, ingress - delay - offset,
						 (ptp_timeinterval)delay << 16, true);

		zassert_equal(ptp_clk.pi.integral, 0.0,
			      "failed fallback must discard the rejected PI correction");
		zassert_equal(ptp_clk.sync_servo_lock_samples, 0);
		zassert_false(ptp_clk.sync_servo_locked);
		zassert_equal(fake_ptp_clock_applied_scaled_ppm, 0);
		zassert_equal(ptp_clk.current_ds.mean_delay, (ptp_timeinterval)delay << 16,
			      "failed step must retain delay state");
		zassert_equal(ptp_clk.timestamp.t2, ingress,
			      "failed step must retain Sync timestamps");
	}

	fake_ptp_clock_get_second_ret = 0;
	fake_ptp_clock_set_ret = 0;
	fake_ptp_clock_time.second = 1;
	fake_ptp_clock_time.nanosecond = 0;
	fake_ptp_clock_set_calls = 0;

	for (int i = 0; i < SYNC_SERVO_LOCK_SAMPLES; i++) {
		ptp_clock_synchronize_with_delay(NSEC_PER_SEC, NSEC_PER_SEC - delay,
						 (ptp_timeinterval)delay << 16, true);
	}

	zassert_equal(fake_ptp_clock_applied_scaled_ppm, 0,
		      "zero-offset samples must not inherit rejected corrections");
	zassert_equal(fake_ptp_clock_set_calls, 0);
	zassert_true(ptp_clk.sync_servo_locked, "servo should reacquire after failure clears");
}

ZTEST(ptp_clock_wakeup, test_rejected_rate_resets_servo_when_step_read_fails)
{
	fake_ptp_clock_time.second = 1;
	fake_ptp_clock_get_second_ret = -EIO;

	check_rate_rejection_step_failure(NSEC_PER_SEC, 50LL * NSEC_PER_MSEC);
}

ZTEST(ptp_clock_wakeup, test_rejected_rate_resets_servo_when_step_set_fails)
{
	fake_ptp_clock_time.second = 1;
	fake_ptp_clock_set_ret = -EIO;

	check_rate_rejection_step_failure(NSEC_PER_SEC, 50LL * NSEC_PER_MSEC);
}

ZTEST(ptp_clock_wakeup, test_rejected_rate_resets_servo_when_step_time_overflows)
{
	fake_ptp_clock_time.second = PRECISION_TIME_MAX / NSEC_PER_SEC;
	fake_ptp_clock_time.nanosecond = PRECISION_TIME_MAX % NSEC_PER_SEC;

	check_rate_rejection_step_failure(PRECISION_TIME_MAX, -50LL * NSEC_PER_MSEC);
}

ZTEST(ptp_clock_wakeup, test_synchronize_steps_persistent_offset_after_locked_outliers)
{
	const uint64_t ingress = NSEC_PER_SEC;
	const int64_t delay = 100;
	const int64_t locked_offset = 5LL * NSEC_PER_MSEC;
	const int64_t persistent_offset = 200LL * NSEC_PER_MSEC;

	ptp_clk.phc = DEVICE_GET(fake_phc);
	ptp_clk.current_ds.mean_delay = (ptp_timeinterval)delay << 16;
	fake_ptp_clock_time.second = 1;

	for (int i = 0; i < SYNC_SERVO_LOCK_SAMPLES; i++) {
		ptp_clock_synchronize(ingress, ingress - delay - locked_offset, true);
	}

	zassert_true(ptp_clk.sync_servo_locked, "servo should lock after stable samples");
	zassert_equal(fake_ptp_clock_rate_adjust_calls, SYNC_SERVO_LOCK_SAMPLES,
		      "stable samples should drive the PI controller");

	ptp_clock_synchronize(ingress, ingress - delay - persistent_offset, true);

	zassert_true(ptp_clk.sync_servo_locked, "one outlier should preserve servo lock");
	zassert_equal(ptp_clk.sync_servo_outlier_samples, 1, "outlier should be counted");
	zassert_equal(fake_ptp_clock_rate_adjust_calls, SYNC_SERVO_LOCK_SAMPLES,
		      "isolated outlier should not change the clock rate");

	ptp_clock_synchronize(ingress, ingress - delay - persistent_offset, true);

	zassert_false(ptp_clk.sync_servo_locked, "consecutive outliers should reset the servo");
	zassert_equal(fake_ptp_clock_rate_adjust_calls, SYNC_SERVO_LOCK_SAMPLES + 1,
		      "second outlier should only restore nominal rate");
	zassert_equal(fake_ptp_clock_applied_scaled_ppm, 0,
		      "servo reset should restore nominal rate");
	zassert_equal(fake_ptp_clock_set_calls, 0, "outliers alone should not step the PHC");

	ptp_clock_synchronize(ingress, ingress - delay - persistent_offset, true);

	zassert_equal(fake_ptp_clock_set_calls, 1,
		      "persistent offset beyond the PI range should step the PHC");
	zassert_equal(fake_ptp_clock_last_set_time.second, 0, "step seconds mismatch");
	zassert_equal(fake_ptp_clock_last_set_time.nanosecond, NSEC_PER_SEC - persistent_offset,
		      "step nanoseconds mismatch");
	zassert_equal(fake_ptp_clock_applied_scaled_ppm, 0,
		      "step should leave the PHC at nominal rate");
}

ZTEST(ptp_clock_wakeup, test_synchronize_steps_large_offset_while_unlocked)
{
	const uint64_t ingress = NSEC_PER_SEC;
	const int64_t delay = 100;
	const int64_t offset = -(SYNC_SERVO_UNLOCKED_STEP_NS + 1);

	ptp_clk.phc = DEVICE_GET(fake_phc);
	ptp_clk.current_ds.mean_delay = (ptp_timeinterval)delay << 16;
	fake_ptp_clock_time.second = 1;

	ptp_clock_synchronize(ingress, ingress - delay - offset, true);

	zassert_equal(fake_ptp_clock_set_calls, 1,
		      "unlocked offset beyond the unlocked step bound should step the PHC");
	zassert_equal(fake_ptp_clock_rate_adjust_calls, 1,
		      "only the servo reset should reach the rate control");
	zassert_equal(fake_ptp_clock_applied_scaled_ppm, 0, "step should use nominal rate");
}

/* The outlier threshold applies only while locked: an unlocked servo steps above
 * the fixed bound, so an offset between the two is slewed.
 */
ZTEST(ptp_clock_wakeup, test_synchronize_slews_unlocked_offset_above_outlier_threshold)
{
	const uint64_t ingress = NSEC_PER_SEC;
	const int64_t delay = 100;
	const int64_t offset = 80LL * NSEC_PER_MSEC;

	ptp_clk.phc = DEVICE_GET(fake_phc);
	ptp_clk.current_ds.mean_delay = (ptp_timeinterval)delay << 16;
	fake_ptp_clock_time.second = 1;

	ptp_clock_synchronize(ingress, ingress - delay - offset, true);

	zassert_equal(fake_ptp_clock_set_calls, 0,
		      "unlocked offset below the fixed bound should not step the PHC");
	zassert_equal(fake_ptp_clock_rate_adjust_calls, 1,
		      "unlocked offset should drive the PI controller");
	zassert_true(fake_ptp_clock_applied_scaled_ppm < 0, "positive offset should slow clock");
}

ZTEST(ptp_clock_wakeup, test_synchronize_good_sample_clears_locked_outlier_count)
{
	const uint64_t ingress = NSEC_PER_SEC;
	const int64_t delay = 100;
	const int64_t locked_offset = 5LL * NSEC_PER_MSEC;
	const int64_t outlier_offset = 200LL * NSEC_PER_MSEC;

	ptp_clk.phc = DEVICE_GET(fake_phc);
	ptp_clk.current_ds.mean_delay = (ptp_timeinterval)delay << 16;
	fake_ptp_clock_time.second = 1;

	for (int i = 0; i < SYNC_SERVO_LOCK_SAMPLES; i++) {
		ptp_clock_synchronize(ingress, ingress - delay - locked_offset, true);
	}

	ptp_clock_synchronize(ingress, ingress - delay - outlier_offset, true);
	zassert_equal(ptp_clk.sync_servo_outlier_samples, 1, "outlier should be counted");

	ptp_clock_synchronize(ingress, ingress - delay - locked_offset, true);

	zassert_true(ptp_clk.sync_servo_locked, "good sample should preserve servo lock");
	zassert_equal(ptp_clk.sync_servo_outlier_samples, 0,
		      "good sample should clear the outlier count");
}

ZTEST(ptp_clock_wakeup, test_synchronize_hard_steps_large_offset_and_resets_delay)
{
	ptp_clk.phc = DEVICE_GET(fake_phc);
	ptp_clk.current_ds.mean_delay = (ptp_timeinterval)100 << 16;
	ptp_clk.timestamp.t3 = 1234;
	ptp_clk.timestamp.t4 = 5678;
	fake_ptp_clock_time.second = 10;
	fake_ptp_clock_time.nanosecond = 500;

	ptp_clock_synchronize(10ULL * NSEC_PER_SEC + 500, 8ULL * NSEC_PER_SEC, true);

	zassert_equal(fake_ptp_clock_get_calls, 2, "hard step should resample PHC time");
	zassert_equal(fake_ptp_clock_set_calls, 1, "large offset should hard-step PHC");
	zassert_equal(fake_ptp_clock_last_set_time.second, 8, "hard-step seconds mismatch");
	zassert_equal(fake_ptp_clock_last_set_time.nanosecond, 100,
		      "hard-step nanoseconds mismatch");
	zassert_equal(ptp_clk.current_ds.mean_delay, 0, "hard step should reset mean delay");
	zassert_equal(ptp_clk.timestamp.t1, 0, "hard step should clear timestamps");
	zassert_equal(fake_ptp_clock_rate_adjust_calls, 1, "hard step should reset servo rate");
	zassert_equal(fake_ptp_clock_applied_scaled_ppm, 0,
		      "servo reset should use nominal rate");
}

ZTEST(ptp_clock_wakeup, test_synchronize_stops_when_hard_step_phc_read_fails)
{
	ptp_clk.phc = DEVICE_GET(fake_phc);
	ptp_clk.current_ds.mean_delay = (ptp_timeinterval)100 << 16;
	fake_ptp_clock_time.second = 10;
	fake_ptp_clock_time.nanosecond = 500;
	fake_ptp_clock_get_second_ret = -EIO;

	ptp_clock_synchronize(10ULL * NSEC_PER_SEC + 500, 8ULL * NSEC_PER_SEC, true);

	zassert_equal(fake_ptp_clock_get_calls, 2, "hard step should resample PHC time");
	zassert_equal(fake_ptp_clock_set_calls, 0, "failed PHC read should prevent hard step");
	zassert_equal(fake_ptp_clock_rate_adjust_calls, 0,
		      "failed hard step should not reset the servo");
	zassert_equal(ptp_clk.current_ds.mean_delay, (ptp_timeinterval)100 << 16,
		      "failed hard step should preserve mean delay");
}

ZTEST_SUITE(ptp_clock_wakeup, NULL, NULL, clock_wakeup_before, NULL, NULL);
