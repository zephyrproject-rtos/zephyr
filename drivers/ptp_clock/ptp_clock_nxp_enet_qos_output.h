/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_PTP_CLOCK_PTP_CLOCK_NXP_ENET_QOS_OUTPUT_H_
#define ZEPHYR_DRIVERS_PTP_CLOCK_PTP_CLOCK_NXP_ENET_QOS_OUTPUT_H_

#include <errno.h>

#include <zephyr/precision_timing/precision_clock_output.h>
#include <zephyr/sys/util.h>

/*
 * Valid targets are integral seconds. Routing halfway through the preceding
 * period avoids exposing that pulse while leaving ample system-workqueue slack.
 */
#define PTP_CLOCK_NXP_ENET_QOS_OUTPUT_PERIOD_NS      ((precision_time_t)NSEC_PER_SEC)
#define PTP_CLOCK_NXP_ENET_QOS_OUTPUT_MIN_LEAD_NS    (20 * (precision_time_t)NSEC_PER_MSEC)
#define PTP_CLOCK_NXP_ENET_QOS_OUTPUT_GATE_LEAD_NS   (500 * (precision_time_t)NSEC_PER_MSEC)
#define PTP_CLOCK_NXP_ENET_QOS_OUTPUT_MAX_RECHECK_NS (250 * (precision_time_t)NSEC_PER_MSEC)
/* Reserve time for pinctrl and verify completion before the target as well. */
#define PTP_CLOCK_NXP_ENET_QOS_OUTPUT_ROUTE_LEAD_NS  (1 * (precision_time_t)NSEC_PER_MSEC)

enum ptp_clock_nxp_enet_qos_output_gate_action {
	PTP_CLOCK_NXP_ENET_QOS_OUTPUT_GATE_WAIT,
	PTP_CLOCK_NXP_ENET_QOS_OUTPUT_GATE_ROUTE,
	PTP_CLOCK_NXP_ENET_QOS_OUTPUT_GATE_MISSED,
};

struct ptp_clock_nxp_enet_qos_output_gate_decision {
	enum ptp_clock_nxp_enet_qos_output_gate_action action;
	precision_time_t delay_ns;
};

enum ptp_clock_nxp_enet_qos_output_gate_state {
	/* The pad is safely low with no pending route, even if a fault is latched. */
	PTP_CLOCK_NXP_ENET_QOS_OUTPUT_DISARMED,
	PTP_CLOCK_NXP_ENET_QOS_OUTPUT_HELD_LOW,
	PTP_CLOCK_NXP_ENET_QOS_OUTPUT_ROUTED_PENDING,
	PTP_CLOCK_NXP_ENET_QOS_OUTPUT_STARTED,
};

/*
 * The pad is only routed in the last half-second before the target.
 * With phase changes serialized, leaving that window on either side means
 * the first edge passed, even if the 32-bit seconds counter has wrapped.
 */
static inline bool ptp_clock_nxp_enet_qos_output_edge_passed(precision_time_t now_ns,
							     precision_time_t target_ns)
{
	return now_ns >= target_ns ||
	       now_ns < target_ns - PTP_CLOCK_NXP_ENET_QOS_OUTPUT_GATE_LEAD_NS;
}

static inline int
ptp_clock_nxp_enet_qos_output_validate(uint32_t channel,
				       const struct precision_clock_output_waveform_config *config)
{
	if (channel != 0U) {
		return -ENOTSUP;
	}
	if (config->width_policy != PRECISION_CLOCK_OUTPUT_WIDTH_PROVIDER_DEFAULT) {
		return config->width_policy == PRECISION_CLOCK_OUTPUT_WIDTH_EXACT ? -ENOTSUP
										  : -EINVAL;
	}
	if (config->first_rising_time < 0 ||
	    config->first_rising_time / NSEC_PER_SEC > UINT32_MAX ||
	    config->period_ns != PTP_CLOCK_NXP_ENET_QOS_OUTPUT_PERIOD_NS ||
	    (config->first_rising_time % PTP_CLOCK_NXP_ENET_QOS_OUTPUT_PERIOD_NS) != 0) {
		return -ERANGE;
	}

	return 0;
}

static inline struct ptp_clock_nxp_enet_qos_output_gate_decision
ptp_clock_nxp_enet_qos_output_gate_decide(precision_time_t now_ns,
					  precision_time_t first_rising_time)
{
	precision_time_t gate_time_ns =
		first_rising_time - PTP_CLOCK_NXP_ENET_QOS_OUTPUT_GATE_LEAD_NS;
	struct ptp_clock_nxp_enet_qos_output_gate_decision decision = {0};

	if (now_ns > first_rising_time - PTP_CLOCK_NXP_ENET_QOS_OUTPUT_ROUTE_LEAD_NS) {
		decision.action = PTP_CLOCK_NXP_ENET_QOS_OUTPUT_GATE_MISSED;
	} else if (now_ns < gate_time_ns) {
		decision.action = PTP_CLOCK_NXP_ENET_QOS_OUTPUT_GATE_WAIT;
		decision.delay_ns =
			MIN(gate_time_ns - now_ns, PTP_CLOCK_NXP_ENET_QOS_OUTPUT_MAX_RECHECK_NS);
	} else {
		decision.action = PTP_CLOCK_NXP_ENET_QOS_OUTPUT_GATE_ROUTE;
	}

	return decision;
}

#endif /* ZEPHYR_DRIVERS_PTP_CLOCK_PTP_CLOCK_NXP_ENET_QOS_OUTPUT_H_ */
