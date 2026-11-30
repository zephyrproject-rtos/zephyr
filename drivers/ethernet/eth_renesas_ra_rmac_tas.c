/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/drivers/ptp_clock.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/time_units.h>
#include "eth_renesas_ra_rmac.h"
#include "eth_renesas_ra_rmac_tas.h"

LOG_MODULE_DECLARE(eth_renesas_ra, CONFIG_ETHERNET_LOG_LEVEL);

#define ETH_TAS_GATE_NUM       BSP_FEATURE_ESWM_ETHA_IPV_QUEUE_NUM
/* Gate time field of a TAS entry, 33.5.1.6.2 Table 33.6 */
#define ETH_TAS_GATE_TIME_MAX  (R_ETHA0_EATASGL1_TASGTL_Msk >> R_ETHA0_EATASGL1_TASGTL_Pos)
/* EATASCTC.TASACT must be greater than this, 33.3.5.11 */
#define ETH_TAS_CYCLE_TIME_MIN 100U
/* Each gate time must be at least this plus EATASHCC.TASJ, 33.5.1.6.2 Figure 33.27 */
#define ETH_TAS_GATE_TIME_MIN  50U
/* Time to configure TAS, before the 2 cycles TAS needs ahead of the start time (33.5.1.6.1) */
#define ETH_TAS_START_MARGIN   (1U * NSEC_PER_MSEC)

/*
 * Fabric latency and jitter in ESWCLK cycles, 31.5.4.1 Fabric Time Arbiter, equations (6) and
 * (7). The other port can start or change speed at any time, so the fabric latency is 2 cycles
 * and the worst-case fabric latency is added to the worst-case fabric jitter, with both ports
 * operating:
 * 1 Gbps: other port at 1 Gbps, jitter 6 + latency 3
 * 100 Mbps: other port at 1 Gbps, jitter 24 + latency 21
 * 10 Mbps is not listed and is handled as 100 Mbps.
 */
#define ETH_TAS_FABRIC_LATENCY      2U
#define ETH_TAS_FABRIC_JITTER_1000M 9U
#define ETH_TAS_FABRIC_JITTER_100M  45U

struct eth_renesas_ra_tas_timing {
	/* clk_phy_tx period in ns */
	uint32_t phy_tx_period;
	/* Time of one bit on the line in ns */
	uint32_t bit_time;
	/* Fabric jitter in ESWCLK cycles */
	uint32_t fabric_jitter;
};

/* ESWCLK period in ns */
static uint32_t eswm_clk_period;

static int eth_renesas_ra_tas_timing_get(enum phy_link_speed speed,
					 struct eth_renesas_ra_tas_timing *timing)
{
	if (PHY_LINK_IS_SPEED_1000M(speed) != 0U) {
		timing->phy_tx_period = 8U;
		timing->bit_time = 1U;
		timing->fabric_jitter = ETH_TAS_FABRIC_JITTER_1000M;
	} else if (PHY_LINK_IS_SPEED_100M(speed) != 0U) {
		timing->phy_tx_period = 40U;
		timing->bit_time = 10U;
		timing->fabric_jitter = ETH_TAS_FABRIC_JITTER_100M;
	} else if (PHY_LINK_IS_SPEED_10M(speed) != 0U) {
		timing->phy_tx_period = 400U;
		timing->bit_time = 100U;
		timing->fabric_jitter = ETH_TAS_FABRIC_JITTER_100M;
	} else {
		return -ENOTSUP;
	}

	return 0;
}

/* Maximum jitter from TAS to the PHY interface, 33.5.1.6.3 equation (9) */
static uint32_t eth_renesas_ra_tas_jitter_calc(const struct eth_renesas_ra_tas_timing *timing)
{
	/* TAS internal, fabric, RMAC asynchronous conversion and gPTP synchronization jitter */
	uint32_t jitter = (2U * eswm_clk_period) + (timing->fabric_jitter * eswm_clk_period) +
			  (eswm_clk_period + timing->phy_tx_period) +
			  CONFIG_ETH_RENESAS_RA_QBV_SYNC_JITTER;

	return MIN(jitter, R_ETHA0_EATASHCC_TASJ_Msk);
}

/* Minimum latency from TAS to the PHY interface, preemption disabled, 33.5.1.6.3 Table 33.10 */
static uint32_t eth_renesas_ra_tas_latency_calc(const struct eth_renesas_ra_tas_timing *timing)
{
	return (8U * eswm_clk_period) + (10U * timing->phy_tx_period) +
	       (ETH_TAS_FABRIC_LATENCY * eswm_clk_period);
}

static void eth_renesas_ra_tas_disable(R_ETHA0_Type *etha)
{
	etha->EATASC &= ~(R_ETHA0_EATASC_TASE_Msk | R_ETHA0_EATASC_TASCC_Msk);
}

static layer3_switch_tas_gate_state_t eth_renesas_ra_tas_gate_state_get(uint8_t gates, uint8_t gate)
{
	return ((gates & BIT(gate)) != 0U) ? LAYER3_SWITCH_TAS_GATE_STATE_OPEN
					   : LAYER3_SWITCH_TAS_GATE_STATE_CLOSE;
}

/* The last row lasts until the end of the cycle */
static uint32_t eth_renesas_ra_tas_row_time_get(const struct eth_renesas_ra_tas *tas, uint16_t row,
						uint32_t offset)
{
	return ((row + 1U) == tas->len) ? (tas->cycle_time - offset) : tas->rows[row].interval;
}

/* Checks the gate control list: length, intervals and the time between gate changes */
static int eth_renesas_ra_tas_rows_check(const struct eth_renesas_ra_tas *tas, uint32_t jitter)
{
	uint32_t gate_time_min = ETH_TAS_GATE_TIME_MIN + jitter;
	uint32_t gate_time = 0U;
	uint64_t total = 0U;
	uint32_t offset = 0U;
	uint32_t time;

	if ((tas->len == 0U) || (tas->cycle_time <= ETH_TAS_CYCLE_TIME_MIN)) {
		LOG_ERR("Invalid gate control list length or cycle time");
		return -EINVAL;
	}

	for (uint16_t i = 0U; i < tas->len; i++) {
		if (tas->rows[i].interval == 0U) {
			LOG_ERR("Gate control list row %u has no interval", i);
			return -EINVAL;
		}

		total += tas->rows[i].interval;
	}

	if (total > tas->cycle_time) {
		LOG_ERR("Gate control list is longer than the cycle time");
		return -EINVAL;
	}

	/* Time between two gate state changes */
	for (uint16_t i = 0U; i < tas->len; i++) {
		if ((i > 0U) && (tas->rows[i].gates != tas->rows[i - 1U].gates)) {
			if (gate_time < gate_time_min) {
				LOG_ERR("Gate time before row %u is shorter than %u ns", i,
					gate_time_min);
				return -EINVAL;
			}

			gate_time = 0U;
		}

		time = eth_renesas_ra_tas_row_time_get(tas, i, offset);
		gate_time += time;
		offset += time;
	}

	if (gate_time < gate_time_min) {
		LOG_ERR("Last gate time is shorter than %u ns", gate_time_min);
		return -EINVAL;
	}

	return 0;
}

/*
 * Converts the rows to TAS entries. Each entry holds a gate state and how long it lasts,
 * the last entry has time 0 to last until the cycle end, 33.5.1.6.2 Table 33.6 and Figure 33.27.
 */
static int eth_renesas_ra_tas_entries_build(struct eth_renesas_ra_tas *tas,
					    layer3_switch_tas_cfg_t *tas_cfg)
{
	uint32_t num = 0U;

	for (uint8_t gate = 0U; gate < ETH_TAS_GATE_NUM; gate++) {
		layer3_switch_tas_gate_cfg_t *gate_cfg = &tas_cfg->gate_cfg_list[gate];
		layer3_switch_tas_gate_state_t state =
			eth_renesas_ra_tas_gate_state_get(tas->rows[0].gates, gate);
		uint32_t first = num;
		uint32_t offset = 0U;
		/* Offset where the current state began */
		uint32_t start = 0U;

		gate_cfg->p_tas_entry_list = &tas->entries[num];
		/* Until the first cycle starts, keep the state of the cycle end */
		gate_cfg->initial_gate_state =
			eth_renesas_ra_tas_gate_state_get(tas->rows[tas->len - 1U].gates, gate);

		for (uint16_t i = 0U; i < tas->len; i++) {
			layer3_switch_tas_gate_state_t row_state =
				eth_renesas_ra_tas_gate_state_get(tas->rows[i].gates, gate);

			if (row_state != state) {
				if (num >= ETH_TAS_ENTRY_NUM) {
					return -EINVAL;
				}

				tas->entries[num].state = state;
				tas->entries[num].time = offset - start;
				num++;
				state = row_state;
				start = offset;
			}

			offset += tas->rows[i].interval;
		}

		if (num >= ETH_TAS_ENTRY_NUM) {
			return -EINVAL;
		}

		tas->entries[num].state = state;
		tas->entries[num].time = 0U;
		num++;

		gate_cfg->tas_entry_num = (uint8_t)(num - first);
	}

	return 0;
}

/* Checks each entry against the TAS RAM time field and, for open gates, the largest frame */
static int eth_renesas_ra_tas_entries_check(const struct eth_renesas_ra_tas *tas,
					    const layer3_switch_tas_cfg_t *tas_cfg,
					    R_ETHA0_Type *etha,
					    const struct eth_renesas_ra_tas_timing *timing,
					    uint32_t jitter)
{
	for (uint8_t gate = 0U; gate < ETH_TAS_GATE_NUM; gate++) {
		const layer3_switch_tas_gate_cfg_t *gate_cfg = &tas_cfg->gate_cfg_list[gate];
		uint32_t mfs = (&etha->EATMFSC0)[gate] & R_ETHA0_EATMFSC0_MFS_Msk;
		/*
		 * minimumOpenTime, 33.5.1.6.2 equation (7): open time that fits a frame of the
		 * queue's maximum frame size
		 */
		uint32_t open_min =
			(((mfs * 8U) + 160U) * timing->bit_time) + jitter + eswm_clk_period;
		uint32_t elapsed = 0U;

		for (uint8_t n = 0U; n < gate_cfg->tas_entry_num; n++) {
			const layer3_switch_tas_entry_t *entry = &gate_cfg->p_tas_entry_list[n];
			/* Time 0: the last entry lasts until the cycle end */
			uint32_t time = (entry->time != 0U) ? entry->time
							     : (tas->cycle_time - elapsed);

			elapsed += time;

			if (entry->time > ETH_TAS_GATE_TIME_MAX) {
				LOG_ERR("Gate %u state lasts longer than %u ns", gate,
					(uint32_t)ETH_TAS_GATE_TIME_MAX);
				return -EINVAL;
			}

			/* Gates without a traffic class get no frames */
			if ((gate < NET_TC_TX_COUNT) &&
			    (entry->state == LAYER3_SWITCH_TAS_GATE_STATE_OPEN) &&
			    (time < open_min)) {
				LOG_ERR("Gate %u open time is shorter than %u ns", gate, open_min);
				return -EINVAL;
			}
		}
	}

	return 0;
}

static int eth_renesas_ra_tas_apply(struct eth_renesas_ra_tas *tas)
{
	R_ETHA0_Type *etha = r_rmac_etha_reg(tas->channel);
	layer3_switch_tas_cfg_t tas_cfg = {0};
	struct eth_renesas_ra_tas_timing timing;
	struct net_ptp_time now;
	uint64_t earliest;
	uint64_t start;
	uint32_t latency;
	uint32_t jitter;
	fsp_err_t fsp_err;
	int ret;

	/* FSP resets the TAS RAM, which a running schedule uses */
	eth_renesas_ra_tas_disable(etha);

	ret = eth_renesas_ra_tas_timing_get(tas->link_speed, &timing);
	if (ret != 0) {
		return ret;
	}

	jitter = etha->EATASHCC_b.TASJ;

	ret = eth_renesas_ra_tas_rows_check(tas, jitter);
	if (ret != 0) {
		return ret;
	}

	ret = eth_renesas_ra_tas_entries_build(tas, &tas_cfg);
	if (ret != 0) {
		LOG_ERR("Gate control list needs more than %u TAS entries",
			(uint32_t)ETH_TAS_ENTRY_NUM);
		return ret;
	}

	ret = eth_renesas_ra_tas_entries_check(tas, &tas_cfg, etha, &timing, jitter);
	if (ret != 0) {
		return ret;
	}

	if (ptp_clock_get(tas->ptp_clock, &now) != 0) {
		return -EIO;
	}

	/*
	 * TAS must be enabled 2 cycles before the start time (33.5.1.6.1), start on a later cycle
	 * if needed.
	 */
	latency = eth_renesas_ra_tas_latency_calc(&timing);
	earliest = (now.second * NSEC_PER_SEC) + now.nanosecond +
		   (2U * (uint64_t)tas->cycle_time) + ETH_TAS_START_MARGIN + latency;
	start = tas->base_time;
	if (start < earliest) {
		start += DIV_ROUND_UP(earliest - start, tas->cycle_time) * tas->cycle_time;
	}

	start -= latency;

	tas_cfg.gptp_timer_number = tas->ptp_timer;
	tas_cfg.cycle_time_start_high = (uint32_t)(start >> 32);
	tas_cfg.cycle_time_start_low = (uint32_t)start;
	tas_cfg.cycle_time = tas->cycle_time;

	fsp_err = R_LAYER3_SWITCH_ConfigureTAS(tas->switch_ctrl, tas->channel, &tas_cfg);
	if (fsp_err == FSP_SUCCESS) {
		fsp_err = R_LAYER3_SWITCH_EnableTAS(tas->switch_ctrl, tas->channel);
	}

	if (fsp_err != FSP_SUCCESS) {
		LOG_ERR("TAS configuration failed, err=%d", fsp_err);
		return -EIO;
	}

	return 0;
}

void eth_renesas_ra_tas_clk_set_rate(uint32_t eswclk_rate)
{
	eswm_clk_period = DIV_ROUND_UP(NSEC_PER_SEC, eswclk_rate);
}

void eth_renesas_ra_tas_init(struct eth_renesas_ra_tas *tas, ether_switch_ctrl_t *switch_ctrl,
			     uint8_t channel, const struct device *ptp_clock, uint8_t ptp_timer)
{
	tas->switch_ctrl = switch_ctrl;
	tas->channel = channel;
	tas->ptp_clock = ptp_clock;
	tas->ptp_timer = ptp_timer;
}

void eth_renesas_ra_tas_link_config(struct eth_renesas_ra_tas *tas, enum phy_link_speed speed)
{
	struct eth_renesas_ra_tas_timing timing;

	tas->link_speed = speed;

	if (eth_renesas_ra_tas_timing_get(speed, &timing) == 0) {
		r_rmac_etha_reg(tas->channel)->EATASHCC = eth_renesas_ra_tas_jitter_calc(&timing);
	}
}

int eth_renesas_ra_tas_update(struct eth_renesas_ra_tas *tas)
{
	int ret;

	if (!tas->enabled) {
		eth_renesas_ra_tas_disable(r_rmac_etha_reg(tas->channel));
		return 0;
	}

	ret = eth_renesas_ra_tas_apply(tas);
	if (ret != 0) {
		tas->enabled = false;
	}

	return ret;
}

int eth_renesas_ra_tas_set(struct eth_renesas_ra_tas *tas, const struct ethernet_qbv_param *param,
			   bool link_up)
{
	uint64_t cycle_time;
	uint16_t row;
	uint8_t gates;

	switch (param->type) {
	case ETHERNET_QBV_PARAM_TYPE_STATUS:
		tas->enabled = param->enabled;
		break;
	case ETHERNET_QBV_PARAM_TYPE_TIME:
		if ((param->cycle_time.second > (UINT32_MAX / NSEC_PER_SEC)) ||
		    (param->base_time.second >= (UINT64_MAX / NSEC_PER_SEC))) {
			return -EINVAL;
		}

		cycle_time = (param->cycle_time.second * NSEC_PER_SEC) +
			     param->cycle_time.nanosecond;
		if (cycle_time > UINT32_MAX) {
			return -EINVAL;
		}

		if (param->extension_time != 0U) {
			return -ENOTSUP;
		}

		tas->base_time = (param->base_time.second * NSEC_PER_SEC) +
				 (param->base_time.fract_nsecond >> 16);
		tas->cycle_time = (uint32_t)cycle_time;
		return 0;
	case ETHERNET_QBV_PARAM_TYPE_GATE_CONTROL_LIST_LEN:
		if (param->gate_control_list_len > CONFIG_ETH_RENESAS_RA_QBV_GCL_LEN) {
			return -EINVAL;
		}

		tas->len = (uint16_t)param->gate_control_list_len;
		return 0;
	case ETHERNET_QBV_PARAM_TYPE_GATE_CONTROL_LIST:
		row = param->gate_control.row;
		if (row >= CONFIG_ETH_RENESAS_RA_QBV_GCL_LEN) {
			return -EINVAL;
		}

		if (param->gate_control.operation != ETHERNET_SET_GATE_STATE) {
			return -ENOTSUP;
		}

		/* Gates without a traffic class stay open */
		gates = (uint8_t)~BIT_MASK(NET_TC_TX_COUNT);
		for (uint8_t tc = 0U; tc < NET_TC_TX_COUNT; tc++) {
			if (param->gate_control.gate_status[tc]) {
				gates |= BIT(tc);
			}
		}

		tas->rows[row].interval = param->gate_control.time_interval;
		tas->rows[row].gates = gates;

		/* A running schedule changes when the last row is set */
		if (!tas->enabled || ((row + 1U) != tas->len)) {
			return 0;
		}
		break;
	default:
		return -ENOTSUP;
	}

	return link_up ? eth_renesas_ra_tas_update(tas) : 0;
}

int eth_renesas_ra_tas_get(const struct eth_renesas_ra_tas *tas, struct ethernet_qbv_param *param)
{
	uint16_t row;

	switch (param->type) {
	case ETHERNET_QBV_PARAM_TYPE_STATUS:
		param->enabled = tas->enabled;
		break;
	case ETHERNET_QBV_PARAM_TYPE_TIME:
		param->base_time.second = tas->base_time / NSEC_PER_SEC;
		param->base_time.fract_nsecond = (tas->base_time % NSEC_PER_SEC) << 16;
		param->cycle_time.second = tas->cycle_time / NSEC_PER_SEC;
		param->cycle_time.nanosecond = tas->cycle_time % NSEC_PER_SEC;
		param->extension_time = 0U;
		break;
	case ETHERNET_QBV_PARAM_TYPE_GATE_CONTROL_LIST_LEN:
		param->gate_control_list_len = tas->len;
		break;
	case ETHERNET_QBV_PARAM_TYPE_GATE_CONTROL_LIST:
		row = param->gate_control.row;
		if (row >= CONFIG_ETH_RENESAS_RA_QBV_GCL_LEN) {
			return -EINVAL;
		}

		param->gate_control.operation = ETHERNET_SET_GATE_STATE;
		param->gate_control.time_interval = tas->rows[row].interval;
		for (uint8_t tc = 0U; tc < NET_TC_TX_COUNT; tc++) {
			param->gate_control.gate_status[tc] =
				(tas->rows[row].gates & BIT(tc)) != 0U;
		}
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}
