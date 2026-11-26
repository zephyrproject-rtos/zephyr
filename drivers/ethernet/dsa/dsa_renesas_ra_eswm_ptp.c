/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Renesas RA ESWM DSA driver: PTP timestamps of the user ports */

#include <zephyr/drivers/ptp_clock.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/sys/util.h>
#include "dsa_renesas_ra_eswm_priv.h"

LOG_MODULE_DECLARE(dsa_renesas_ra_eswm, CONFIG_ETHERNET_LOG_LEVEL);

/* TX timestamp queue length, including the LINKFIX descriptor */
#define ESWM_TS_QUEUE_LEN 8
/* The TX timestamp result can come after the TX completion */
#define ESWM_TS_TIMEOUT_US 2000

/* TX timestamp descriptors per gPTP timer, shared by the ports using that timer */
static layer3_switch_ts_reception_process_descriptor_t
	eswm_ts_desc[BSP_FEATURE_ESWM_GPTP_TIMER_NUM][ESWM_TS_QUEUE_LEN] __eswm_desc;

BUILD_ASSERT((sizeof(eswm_ts_desc[0]) % 32U) == 0U,
	     "TX timestamp queue size must be a multiple of 32 bytes");

/* FSP keeps pointers to the queue configurations */
static layer3_switch_descriptor_queue_cfg_t eswm_ts_queue_cfg[BSP_FEATURE_ETHER_NUM_CHANNELS];

/* Tag of the next TX timestamp, used under the TX lock */
static uint8_t eswm_ts_tag;

/* The timestamp has only the lower 32 bits of seconds, take the upper bits from now */
static bool eswm_ptp_ts_to_pkt(const struct eswm_port *port, uint32_t sec_lower, uint32_t ns,
			       struct net_pkt *pkt)
{
	struct net_ptp_time now;
	struct net_ptp_time tm;

	if ((port->config->ptp_clock == NULL) ||
	    (ptp_clock_get(port->config->ptp_clock, &now) != 0)) {
		return false;
	}

	tm.second = (now.second & ~(uint64_t)UINT32_MAX) | sec_lower;
	if ((tm.second > now.second) && (tm.second > UINT32_MAX)) {
		tm.second -= (uint64_t)UINT32_MAX + 1U;
	}
	tm.nanosecond = ns;

	net_pkt_set_timestamp(pkt, &tm);

	return true;
}

void eswm_ptp_rx_timestamp(const struct eswm_port *port, const layer3_switch_descriptor_t *desc,
			   struct net_pkt *pkt)
{
	if ((desc->reception_ethernet_descriptor.tsv != 0U) &&
	    eswm_ptp_ts_to_pkt(port, desc->reception_ethernet_descriptor.tss,
			       desc->reception_ethernet_descriptor.tsns, pkt)) {
		net_pkt_set_rx_timestamping(pkt, true);
	}
}

bool eswm_ptp_tx_request(const struct eswm_port *port, struct net_pkt *pkt,
			 layer3_switch_descriptor_t *desc)
{
	if ((port->config->ptp_clock == NULL) || !net_pkt_is_tx_timestamping(pkt)) {
		return false;
	}

	desc->info1_tx.txc = 1U;
	desc->info1_tx.tn = port->config->ptp_timer & 1U;
	desc->info1_tx.tsun = eswm_ts_tag;
	eswm_ts_tag++;

	return true;
}

/*
 * Frees the results in the queue of the port's timer and returns the one of tag.
 * One TX timestamp is pending at a time, so any other result is stale.
 */
static bool eswm_ptp_ts_take(const struct eswm_port *port, uint8_t tag, uint32_t *sec_lower,
			     uint32_t *ns)
{
	layer3_switch_ts_reception_process_descriptor_t *ts_desc =
		eswm_ts_desc[port->config->ptp_timer];
	bool found = false;

	/* Skip the last descriptor, it is the LINKFIX */
	for (uint32_t i = 0U; i < (ESWM_TS_QUEUE_LEN - 1U); i++) {
		struct st_ts_reception_descriptor_result *result =
			&ts_desc[i].ts_reception_descriptor_result;

		if (result->dt == LAYER3_SWITCH_DESCRIPTOR_TYPE_FEMPTY_ND) {
			continue;
		}

		if (!found && (result->tsun == tag) && (result->dpn == port->config->channel)) {
			*sec_lower = result->tss;
			*ns = result->tsns;
			found = true;
		} else {
			LOG_DBG("Drop stale TX timestamp, tsun %u", result->tsun);
		}

		result->dt = LAYER3_SWITCH_DESCRIPTOR_TYPE_FEMPTY_ND;
	}

	return found;
}

void eswm_ptp_tx_timestamp(const struct eswm_port *port, struct net_pkt *pkt,
			   const layer3_switch_descriptor_t *desc)
{
	uint8_t tag = desc->info1_tx.tsun;
	uint32_t sec_lower = 0U;
	uint32_t ns = 0U;

	if (!WAIT_FOR(eswm_ptp_ts_take(port, tag, &sec_lower, &ns), ESWM_TS_TIMEOUT_US,
		      k_busy_wait(1))) {
		LOG_DBG("No TX timestamp");
		return;
	}

	if (eswm_ptp_ts_to_pkt(port, sec_lower, ns, pkt)) {
		net_if_add_tx_timestamp(pkt);
	}
}

void eswm_ptp_timer_set(const struct eswm_port *port)
{
	eswm_rmac_reg(port->config->channel)->MTRC_b.DTN = port->config->ptp_timer;
}

int eswm_ptp_init(ether_switch_ctrl_t *ctrl)
{
	/*
	 * FSP selects the TX timestamp queue and its timer from the port mask, so
	 * each user port gets a queue. The queues of a timer share its descriptors.
	 */
	for (uint8_t channel = 0U; channel < BSP_FEATURE_ETHER_NUM_CHANNELS; channel++) {
		const struct eswm_port *port = eswm_ports[channel];
		uint32_t index;

		if (port == NULL) {
			continue;
		}

		/* For a TX timestamp queue, FSP ignores type and p_descriptor_array */
		eswm_ts_queue_cfg[channel] = (layer3_switch_descriptor_queue_cfg_t){
			.descriptor_format = LAYER3_SWITCH_DISCRIPTOR_FORMTAT_TX_TIMESTAMP,
			.type = LAYER3_SWITCH_QUEUE_TYPE_RX,
			.p_descriptor_array = NULL,
			.p_ts_descriptor_array = eswm_ts_desc[port->config->ptp_timer],
			.array_length = ESWM_TS_QUEUE_LEN,
			.ports = BIT(channel),
		};

		if (R_LAYER3_SWITCH_CreateDescriptorQueue(ctrl, &index,
							  &eswm_ts_queue_cfg[channel]) !=
		    FSP_SUCCESS) {
			return -EIO;
		}
	}

	return 0;
}
