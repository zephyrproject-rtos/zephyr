/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The TAS and CBS parameters of a port are stored in zephyr_cfg in shaper context
 * The TAS and CBS register values are calculated from zephyr_cfg and the link speed, 
 * so only while the link is up:
 * - With the link down, a parameter is checked on its own and stored.
 * - With the link up, a parameter is set in a copy of zephyr_cfg and the register values are
 *   calculated from the copy. If they are valid, they are written to the registers and the copy
 *   replaces zephyr_cfg. Otherwise the request fails and nothing changes. 
 * - At link up, the register values are calculated from zephyr_cfg and written. If they are not
 *   valid, an error is logged and TAS and CBS are disabled until the next valid parameter or
 *   link up.
 *
 * While TAS is disabled, the rows are not checked and CBS is calculated with the gates always
 * open. While it is enabled, each TAS parameter must leave a valid schedule, so a schedule that
 * takes several parameters to change is set with TAS disabled.
 *
 * Call flow
 *
 *   shaper_set_config()
 *     shaper_param_check()
 *     tas_store() or cbs_store()
 *     shaper_update()
 *
 *   shaper_link_config()             ETHA in CONFIG mode: TAS jitter, link speed
 *   shaper_link_up()                 ETHA in OPERATION mode
 *     shaper_update()
 *     shaper_disable()               when shaper_update() fails
 *   shaper_link_down()
 *
 *   shaper_update()
 *     tas_calc()                     link up only
 *       tas_rows_check()
 *       tas_entries_build()
 *       tas_entries_check()
 *     cbs_calc()                     link up only
 *       cbs_interference_calc()
 *     shaper_write()                 link up only
 *
 *   shaper_write()
 *     tas_write()
 *       tas_start_time_set()
 *       tas_disable()
 *       R_LAYER3_SWITCH_ConfigureTAS(), R_LAYER3_SWITCH_EnableTAS()
 *     cbs_write()
 *       R_LAYER3_SWITCH_ConfigureCBS()
 *
 */

#include <errno.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/time_units.h>
#if defined(CONFIG_ETH_RENESAS_RA_QBV)
#include <zephyr/drivers/ptp_clock.h>
#endif
#include "eth_renesas_ra_rmac.h"
#include "eth_renesas_ra_rmac_shaper.h"

LOG_MODULE_DECLARE(eth_renesas_ra, CONFIG_ETHERNET_LOG_LEVEL);

#if defined(CONFIG_ETH_RENESAS_RA_QAV)
#define ETH_CBS_PERCENT_MAX 100U
#define ETH_CBS_RATE_10M    10000000U
#define ETH_CBS_RATE_100M   100000000U
#define ETH_CBS_RATE_1000M  1000000000U
/* Limit of the sum of the shaped queues in %, 33.5.1.5.1 */
#define ETH_CBS_PERCENT_MAX_TOTAL 70U
/* EACAIVCn.CIV is in 1/65536 byte per ESWCLK cycle */
#define ETH_CBS_CIV_FRACTION_BITS 16U
/* requestDelay in ESWCLK cycles, 33.5.1.5.1 equation (2) */
#define ETH_CBS_REQUEST_DELAY     50U
/* Preamble and inter frame gap in bytes, 33.5.1.5.2 */
#define ETH_CBS_FRAME_OVERHEAD    20U
#endif /* CONFIG_ETH_RENESAS_RA_QAV */

/* Register values calculated from zephyr_cfg */
struct eth_renesas_ra_shaper_hw_cfg {
#if defined(CONFIG_ETH_RENESAS_RA_QBV)
	/* Points to tas_entries, empty while TAS is disabled */
	layer3_switch_tas_cfg_t tas_cfg;
#endif /* CONFIG_ETH_RENESAS_RA_QBV */
	/* Open time in ns of each TAS gate in a cycle, 0 while TAS is disabled */
	uint32_t open_time[BSP_FEATURE_ESWM_ETHA_IPV_QUEUE_NUM];
#if defined(CONFIG_ETH_RENESAS_RA_QAV)
	layer3_switch_cbs_credit_cfg_t credit_cfg;
	/* Idle slope in bit/s of each queue, 0 when not shaped */
	uint32_t idle_slope[NET_TC_TX_COUNT];
#endif /* CONFIG_ETH_RENESAS_RA_QAV */
};

/* ESWCLK frequency in Hz */
static uint32_t eswm_clk_rate;

#if defined(CONFIG_ETH_RENESAS_RA_QBV)
#define ETH_TAS_GATE_NUM       BSP_FEATURE_ESWM_ETHA_IPV_QUEUE_NUM
/* Maximum gate time of a TAS entry, 33.5.1.6.2 Table 33.6 */
#define ETH_TAS_GATE_TIME_MAX  (R_ETHA0_EATASGL1_TASGTL_Msk >> R_ETHA0_EATASGL1_TASGTL_Pos)
/* EATASCTC.TASACT lower limit (exclusive), 33.3.5.11 */
#define ETH_TAS_CYCLE_TIME_MIN 100U
/* Minimum gate time without EATASHCC.TASJ, 33.5.1.6.2 Figure 33.27 */
#define ETH_TAS_GATE_TIME_MIN  50U
/* Software margin for writing the TAS configuration */
#define ETH_TAS_START_MARGIN   (1U * NSEC_PER_MSEC)

/*
 * Minimum fabric latency and worst-case fabric jitter in ESWCLK cycles, 31.5.4.1 equations (6)
 * and (7).
 */
#define ETH_TAS_FABRIC_LATENCY      2U
#define ETH_TAS_FABRIC_JITTER_1000M 9U
#define ETH_TAS_FABRIC_JITTER_100M  45U

struct eth_renesas_ra_tas_timing {
	/* clk_phy_tx period in ns */
	uint32_t phy_tx_period;
	/* Bit time in ns */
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

static uint32_t
eth_renesas_ra_tas_row_time_get(const struct eth_renesas_ra_shaper_zephyr_cfg *cfg, uint16_t row,
				uint32_t offset)
{
  /* The last row runs to the end of the cycle */
	return ((row + 1U) == cfg->tas.len) ? (cfg->tas.cycle_time - offset)
					    : cfg->tas.rows[row].interval;
}

/* Checks the list length, the row intervals and the time between gate state changes */
static int eth_renesas_ra_tas_rows_check(const struct eth_renesas_ra_shaper_zephyr_cfg *cfg,
					 uint32_t jitter)
{
	uint32_t gate_time_min = ETH_TAS_GATE_TIME_MIN + jitter;
	uint32_t gate_time = 0U;
	uint64_t total = 0U;
	uint32_t offset = 0U;
	uint32_t time;

	if ((cfg->tas.len == 0U) || (cfg->tas.cycle_time <= ETH_TAS_CYCLE_TIME_MIN)) {
		LOG_DBG("Invalid gate control list length or cycle time");
		return -EINVAL;
	}

	for (uint16_t i = 0U; i < cfg->tas.len; i++) {
		if (cfg->tas.rows[i].interval == 0U) {
			LOG_DBG("Gate control list row %u has no interval", i);
			return -EINVAL;
		}

		total += cfg->tas.rows[i].interval;
	}

	if (total > cfg->tas.cycle_time) {
		LOG_DBG("Gate control list is longer than the cycle time");
		return -EINVAL;
	}

	for (uint16_t i = 0U; i < cfg->tas.len; i++) {
		if ((i > 0U) && (cfg->tas.rows[i].gates != cfg->tas.rows[i - 1U].gates)) {
			if (gate_time < gate_time_min) {
				LOG_DBG("Gate time before row %u is shorter than %u ns", i,
					gate_time_min);
				return -EINVAL;
			}

			gate_time = 0U;
		}

		time = eth_renesas_ra_tas_row_time_get(cfg, i, offset);
		gate_time += time;
		offset += time;
	}

	if (gate_time < gate_time_min) {
		LOG_DBG("Last gate time is shorter than %u ns", gate_time_min);
		return -EINVAL;
	}

	return 0;
}

/*
 * Converts the rows to TAS entries per gate, 33.5.1.6.2 Table 33.6 and Figure 33.27. The last
 * entry of a gate has time 0 and runs to the end of the cycle.
 */
static int eth_renesas_ra_tas_entries_build(const struct eth_renesas_ra_shaper_zephyr_cfg *cfg,
					    layer3_switch_tas_entry_t *entries,
					    layer3_switch_tas_cfg_t *tas_cfg)
{
	uint32_t num = 0U;

	for (uint8_t gate = 0U; gate < ETH_TAS_GATE_NUM; gate++) {
		layer3_switch_tas_gate_cfg_t *gate_cfg = &tas_cfg->gate_cfg_list[gate];
		layer3_switch_tas_gate_state_t state =
			eth_renesas_ra_tas_gate_state_get(cfg->tas.rows[0].gates, gate);
		uint32_t first = num;
		uint32_t offset = 0U;
		/* Start of the current state */
		uint32_t start = 0U;

		gate_cfg->p_tas_entry_list = &entries[num];
		/* Before the first cycle, use the state of the last row */
		gate_cfg->initial_gate_state =
			eth_renesas_ra_tas_gate_state_get(cfg->tas.rows[cfg->tas.len - 1U].gates, gate);

		for (uint16_t i = 0U; i < cfg->tas.len; i++) {
			layer3_switch_tas_gate_state_t row_state =
				eth_renesas_ra_tas_gate_state_get(cfg->tas.rows[i].gates, gate);

			if (row_state != state) {
				if (num >= ETH_TAS_ENTRY_NUM) {
					return -EINVAL;
				}

				entries[num].state = state;
				entries[num].time = offset - start;
				num++;
				state = row_state;
				start = offset;
			}

			offset += cfg->tas.rows[i].interval;
		}

		if (num >= ETH_TAS_ENTRY_NUM) {
			return -EINVAL;
		}

		entries[num].state = state;
		entries[num].time = 0U;
		num++;

		gate_cfg->tas_entry_num = (uint8_t)(num - first);
	}

	return 0;
}

/*
 * Checks the entry times against the TAS RAM field and the open times against the frame size,
 * and sums the open time of each gate minus the jitter at each close.
 */
static int eth_renesas_ra_tas_entries_check(const struct eth_renesas_ra_shaper_zephyr_cfg *cfg,
					    const layer3_switch_tas_cfg_t *tas_cfg,
					    R_ETHA0_Type *etha,
					    const struct eth_renesas_ra_tas_timing *timing,
					    uint32_t jitter, uint32_t *open_time)
{
	for (uint8_t gate = 0U; gate < ETH_TAS_GATE_NUM; gate++) {
		const layer3_switch_tas_gate_cfg_t *gate_cfg = &tas_cfg->gate_cfg_list[gate];
		const layer3_switch_tas_entry_t *entry = gate_cfg->p_tas_entry_list;
		uint8_t num = gate_cfg->tas_entry_num;
		uint32_t mfs = (&etha->EATMFSC0)[gate] & R_ETHA0_EATMFSC0_MFS_Msk;
		/* minimumOpenTime, 33.5.1.6.2 equation (7) */
		uint32_t open_min =
			(((mfs * 8U) + 160U) * timing->bit_time) + jitter + eswm_clk_period;
		uint32_t elapsed = 0U;
		uint32_t time;

		for (uint8_t n = 0U; n < num; n++) {
			/* Time 0 runs to the end of the cycle */
			time = (entry[n].time != 0U) ? entry[n].time
						     : (cfg->tas.cycle_time - elapsed);
			elapsed += time;

			if (entry[n].time > ETH_TAS_GATE_TIME_MAX) {
				LOG_DBG("Gate %u state lasts longer than %u ns", gate,
					(uint32_t)ETH_TAS_GATE_TIME_MAX);
				return -EINVAL;
			}

			if (entry[n].state != LAYER3_SWITCH_TAS_GATE_STATE_OPEN) {
				continue;
			}

			/* Gates without a traffic class carry no frames */
			if ((gate < NET_TC_TX_COUNT) && (time < open_min)) {
				LOG_DBG("Gate %u open time is shorter than %u ns", gate, open_min);
				return -EINVAL;
			}

			open_time[gate] += time;

			/* The gate closes after this entry. The first entry follows the last. */
			if (entry[(n + 1U) % num].state != LAYER3_SWITCH_TAS_GATE_STATE_OPEN) {
				open_time[gate] -= jitter;
			}
		}
	}

	return 0;
}

/* Builds the TAS entries of the rows in tas_entries. */
static int eth_renesas_ra_tas_calc(struct eth_renesas_ra_shaper *sh,
				   const struct eth_renesas_ra_shaper_zephyr_cfg *cfg,
				   struct eth_renesas_ra_shaper_hw_cfg *hw_cfg)
{
	layer3_switch_tas_cfg_t *tas_cfg = &hw_cfg->tas_cfg;
	R_ETHA0_Type *etha = r_rmac_etha_reg(sh->channel);
	struct eth_renesas_ra_tas_timing timing;
	uint32_t jitter;
	int ret;

	ret = eth_renesas_ra_tas_timing_get(sh->link_speed, &timing);
	if (ret != 0) {
		return ret;
	}

	jitter = etha->EATASHCC_b.TASJ;

	ret = eth_renesas_ra_tas_rows_check(cfg, jitter);
	if (ret != 0) {
		return ret;
	}

	ret = eth_renesas_ra_tas_entries_build(cfg, sh->tas_entries, tas_cfg);
	if (ret != 0) {
		LOG_DBG("Gate control list needs more than %u TAS entries",
			(uint32_t)ETH_TAS_ENTRY_NUM);
		return ret;
	}

	ret = eth_renesas_ra_tas_entries_check(cfg, tas_cfg, etha, &timing, jitter,
					       hw_cfg->open_time);
	if (ret != 0) {
		return ret;
	}

	tas_cfg->gptp_timer_number = sh->ptp_timer;
	tas_cfg->cycle_time = cfg->tas.cycle_time;

	return 0;
}

/* Sets the start time to the base time, or to a later cycle if the base time is too close */
static int eth_renesas_ra_tas_start_time_set(const struct eth_renesas_ra_shaper *sh,
					     const struct eth_renesas_ra_shaper_zephyr_cfg *cfg,
					     layer3_switch_tas_cfg_t *tas_cfg)
{
	uint32_t cycle_time = tas_cfg->cycle_time;
	struct eth_renesas_ra_tas_timing timing;
	struct net_ptp_time now;
	uint64_t earliest;
	uint64_t start;
	uint32_t latency;
	int ret;

	ret = eth_renesas_ra_tas_timing_get(sh->link_speed, &timing);
	if (ret != 0) {
		return ret;
	}

	if (ptp_clock_get(sh->ptp_clock, &now) != 0) {
		return -EIO;
	}

	/* TAS must be enabled 2 cycles before the start time, 33.5.1.6.1 */
	latency = eth_renesas_ra_tas_latency_calc(&timing);
	earliest = (now.second * NSEC_PER_SEC) + now.nanosecond + (2U * (uint64_t)cycle_time) +
		   ETH_TAS_START_MARGIN + latency;
	start = cfg->tas.base_time;
	if (start < earliest) {
		start += DIV_ROUND_UP(earliest - start, cycle_time) * cycle_time;
	}

	start -= latency;

	tas_cfg->cycle_time_start_high = (uint32_t)(start >> 32);
	tas_cfg->cycle_time_start_low = (uint32_t)start;

	return 0;
}

static int eth_renesas_ra_tas_write(struct eth_renesas_ra_shaper *sh,
				    const struct eth_renesas_ra_shaper_zephyr_cfg *cfg,
				    layer3_switch_tas_cfg_t *tas_cfg)
{
	R_ETHA0_Type *etha = r_rmac_etha_reg(sh->channel);
	fsp_err_t fsp_err;
	int ret;

	ret = eth_renesas_ra_tas_start_time_set(sh, cfg, tas_cfg);
	if (ret != 0) {
		LOG_ERR("TAS start time not set, err=%d", ret);
		return ret;
	}

	/* R_LAYER3_SWITCH_ConfigureTAS() clears the TAS RAM the running schedule uses */
	eth_renesas_ra_tas_disable(etha);

	fsp_err = R_LAYER3_SWITCH_ConfigureTAS(sh->switch_ctrl, sh->channel, tas_cfg);
	if (fsp_err == FSP_SUCCESS) {
		fsp_err = R_LAYER3_SWITCH_EnableTAS(sh->switch_ctrl, sh->channel);
	}

	if (fsp_err != FSP_SUCCESS) {
		LOG_ERR("TAS configuration failed, err=%d", fsp_err);
		return -EIO;
	}

	return 0;
}

/* Stores a TAS parameter that passed eth_renesas_ra_shaper_param_check() */
static void eth_renesas_ra_tas_store(struct eth_renesas_ra_shaper_zephyr_cfg *cfg,
				     const struct ethernet_qbv_param *param)
{
	uint16_t row;
	uint8_t gates;

	switch (param->type) {
	case ETHERNET_QBV_PARAM_TYPE_STATUS:
		cfg->tas.enabled = param->enabled;
		break;
	case ETHERNET_QBV_PARAM_TYPE_TIME:
		cfg->tas.base_time = (param->base_time.second * NSEC_PER_SEC) +
				     (param->base_time.fract_nsecond >> 16);
		cfg->tas.cycle_time = (uint32_t)((param->cycle_time.second * NSEC_PER_SEC) +
						 param->cycle_time.nanosecond);
		break;
	case ETHERNET_QBV_PARAM_TYPE_GATE_CONTROL_LIST_LEN:
		cfg->tas.len = (uint16_t)param->gate_control_list_len;
		break;
	case ETHERNET_QBV_PARAM_TYPE_GATE_CONTROL_LIST:
		row = param->gate_control.row;
		/* Gates without a traffic class stay open */
		gates = (uint8_t)~BIT_MASK(NET_TC_TX_COUNT);
		for (uint8_t tc = 0U; tc < NET_TC_TX_COUNT; tc++) {
			if (param->gate_control.gate_status[tc]) {
				gates |= BIT(tc);
			}
		}

		cfg->tas.rows[row].interval = param->gate_control.time_interval;
		cfg->tas.rows[row].gates = gates;
		break;
	default:
		break;
	}
}

static int eth_renesas_ra_tas_get(const struct eth_renesas_ra_shaper_zephyr_cfg *cfg,
				  struct ethernet_qbv_param *param)
{
	uint16_t row;

	switch (param->type) {
	case ETHERNET_QBV_PARAM_TYPE_STATUS:
		param->enabled = cfg->tas.enabled;
		break;
	case ETHERNET_QBV_PARAM_TYPE_TIME:
		param->base_time.second = cfg->tas.base_time / NSEC_PER_SEC;
		param->base_time.fract_nsecond = (cfg->tas.base_time % NSEC_PER_SEC) << 16;
		param->cycle_time.second = cfg->tas.cycle_time / NSEC_PER_SEC;
		param->cycle_time.nanosecond = cfg->tas.cycle_time % NSEC_PER_SEC;
		param->extension_time = 0U;
		break;
	case ETHERNET_QBV_PARAM_TYPE_GATE_CONTROL_LIST_LEN:
		param->gate_control_list_len = cfg->tas.len;
		break;
	case ETHERNET_QBV_PARAM_TYPE_GATE_CONTROL_LIST:
		row = param->gate_control.row;
		if (row >= CONFIG_ETH_RENESAS_RA_QBV_GCL_LEN) {
			return -EINVAL;
		}

		param->gate_control.operation = ETHERNET_SET_GATE_STATE;
		param->gate_control.time_interval = cfg->tas.rows[row].interval;
		for (uint8_t tc = 0U; tc < NET_TC_TX_COUNT; tc++) {
			param->gate_control.gate_status[tc] =
				(cfg->tas.rows[row].gates & BIT(tc)) != 0U;
		}
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}
#endif /* CONFIG_ETH_RENESAS_RA_QBV */

#if defined(CONFIG_ETH_RENESAS_RA_QAV)
static uint32_t eth_renesas_ra_cbs_link_rate_get(const struct eth_renesas_ra_shaper *sh)
{
	if (PHY_LINK_IS_SPEED_1000M(sh->link_speed) != 0U) {
		return ETH_CBS_RATE_1000M;
	}

	if (PHY_LINK_IS_SPEED_100M(sh->link_speed) != 0U) {
		return ETH_CBS_RATE_100M;
	}

	if (PHY_LINK_IS_SPEED_10M(sh->link_speed) != 0U) {
		return ETH_CBS_RATE_10M;
	}

	return 0U;
}

/* Idle slope in bit/s. */
static uint32_t eth_renesas_ra_cbs_idle_slope_calc(uint32_t idle_slope, uint8_t bandwidth,
						   uint32_t rate)
{
	if (idle_slope != 0U) {
		return idle_slope;
	}

	return (uint32_t)(((uint64_t)rate * bandwidth) / ETH_CBS_PERCENT_MAX);
}

static uint32_t eth_renesas_ra_cbs_mfs_get(R_ETHA0_Type *etha, uint8_t q)
{
	return (&etha->EATMFSC0)[q] & R_ETHA0_EATMFSC0_MFS_Msk;
}

/* maxInterferenceSize in bits, 33.5.1.5.2 equation (3) */
static uint64_t eth_renesas_ra_cbs_interference_calc(R_ETHA0_Type *etha, uint8_t q, uint8_t shaped)
{
	/* Largest frame of the queues below */
	uint32_t low_max = 0U;
	uint64_t size = 0U;
	uint32_t burst;

	for (uint8_t i = 0U; i < q; i++) {
		low_max = MAX(low_max, eth_renesas_ra_cbs_mfs_get(etha, i));
	}

	if (q > 0U) {
		size = low_max + ETH_CBS_FRAME_OVERHEAD;
	}

	size += eth_renesas_ra_cbs_mfs_get(etha, q) + ETH_CBS_FRAME_OVERHEAD;

	for (uint8_t i = q + 1U; i < BSP_FEATURE_ESWM_ETHA_IPV_QUEUE_NUM; i++) {
		low_max = MAX(low_max, eth_renesas_ra_cbs_mfs_get(etha, i - 1U));
		/* An unshaped queue can send all the frames of its queue in a burst */
		burst = ((shaped & BIT(i)) != 0U) ? 1U
						  : ((&etha->EATDQDC0)[i] & R_ETHA0_EATDQDC0_DQD_Msk);
		size += ((uint64_t)burst * eth_renesas_ra_cbs_mfs_get(etha, i)) + low_max +
			(2U * ETH_CBS_FRAME_OVERHEAD);
	}

	return size * 8U;
}

/*
 * Calculates the credit values, 33.5.1.5.1 equations (1) and (2). Credit is earned only while the
 * gate is open, so the TAS cycle and open times in hw_cfg are used.
 */
static int eth_renesas_ra_cbs_calc(const struct eth_renesas_ra_shaper *sh,
				   const struct eth_renesas_ra_shaper_zephyr_cfg *cfg,
				   struct eth_renesas_ra_shaper_hw_cfg *hw_cfg)
{
	layer3_switch_cbs_credit_cfg_t *credit_cfg = &hw_cfg->credit_cfg;
	R_ETHA0_Type *etha = r_rmac_etha_reg(sh->channel);
	uint32_t rate = eth_renesas_ra_cbs_link_rate_get(sh);
	uint64_t clk_bits = 8ULL * eswm_clk_rate;
	const uint32_t *open_time = hw_cfg->open_time;
	uint32_t cycle_time = 0U;
	uint8_t civ_set = 0U;
	uint64_t sum = 0U;
	uint64_t slope;
	uint64_t civ;
	uint64_t cul;

#if defined(CONFIG_ETH_RENESAS_RA_QBV)
	cycle_time = hw_cfg->tas_cfg.cycle_time;
#endif /* CONFIG_ETH_RENESAS_RA_QBV */

	if (cfg->cbs.enabled == 0U) {
		return 0;
	}

	if (rate == 0U) {
		LOG_DBG("Link speed is not supported");
		return -ENOTSUP;
	}

	for (uint8_t q = 0U; q < NET_TC_TX_COUNT; q++) {
		if ((cfg->cbs.enabled & BIT(q)) == 0U) {
			continue;
		}

		slope = eth_renesas_ra_cbs_idle_slope_calc(cfg->cbs.idle_slope[q],
							   cfg->cbs.bandwidth[q], rate);
		if (slope == 0U) {
			continue;
		}

		if (slope > rate) {
			LOG_DBG("Queue %u idle slope is above the link rate", q);
			return -EINVAL;
		}

		hw_cfg->idle_slope[q] = (uint32_t)slope;
		sum += slope;

		/* Credit is earned only while the gate is open */
		if (cycle_time != 0U) {
			if (open_time[q] == 0U) {
				LOG_DBG("Queue %u gate is never open", q);
				return -EINVAL;
			}

			slope = ((slope * cycle_time) + (open_time[q] / 2U)) / open_time[q];
			if (slope > rate) {
				LOG_DBG("Queue %u idle slope is above the link rate while open", q);
				return -EINVAL;
			}
		}

		civ = ((slope << ETH_CBS_CIV_FRACTION_BITS) + (clk_bits / 2U)) / clk_bits;
		if ((civ == 0U) || (civ > R_ETHA0_EACAIVC0_CIV_Msk)) {
			LOG_DBG("Queue %u idle slope does not fit EACAIVC", q);
			return -EINVAL;
		}

		credit_cfg->civ_list[q] = (uint32_t)civ;
		civ_set |= BIT(q);
	}

	/* The limit is on the unscaled rates. Queues open at the same time can still exceed it. */
	if ((sum * ETH_CBS_PERCENT_MAX) >= ((uint64_t)rate * ETH_CBS_PERCENT_MAX_TOTAL)) {
		LOG_DBG("Shaped queues use %u %% or more of the link", ETH_CBS_PERCENT_MAX_TOTAL);
		return -EINVAL;
	}

	for (uint8_t q = 0U; q < NET_TC_TX_COUNT; q++) {
		if ((civ_set & BIT(q)) == 0U) {
			continue;
		}

		cul = eth_renesas_ra_cbs_interference_calc(etha, q, civ_set) * eswm_clk_rate;
		cul = DIV_ROUND_UP(cul, rate) + ETH_CBS_REQUEST_DELAY;
		cul = DIV_ROUND_UP(cul * credit_cfg->civ_list[q], BIT64(ETH_CBS_CIV_FRACTION_BITS));
		credit_cfg->cul_list[q] = (uint32_t)MIN(cul, R_ETHA0_EACAULC0_CUL_Msk);
	}

	return 0;
}

static int eth_renesas_ra_cbs_write(struct eth_renesas_ra_shaper *sh,
				    const layer3_switch_cbs_credit_cfg_t *credit_cfg)
{
	fsp_err_t fsp_err;

	fsp_err = R_LAYER3_SWITCH_ConfigureCBS(sh->switch_ctrl, sh->channel, credit_cfg);
	if (fsp_err != FSP_SUCCESS) {
		LOG_ERR("CBS configuration failed, err=%d", fsp_err);
		return -EIO;
	}

	return 0;
}

static void eth_renesas_ra_cbs_disable(struct eth_renesas_ra_shaper *sh)
{
	const layer3_switch_cbs_credit_cfg_t credit_cfg = {0};

	(void)memset(sh->oper_idle_slope, 0, sizeof(sh->oper_idle_slope));
	(void)eth_renesas_ra_cbs_write(sh, &credit_cfg);
}

/* Stores a CBS parameter that passed eth_renesas_ra_shaper_param_check() */
static void eth_renesas_ra_cbs_store(struct eth_renesas_ra_shaper_zephyr_cfg *cfg,
				     const struct ethernet_qav_param *param)
{
	uint8_t q = (uint8_t)param->queue_id;

	switch (param->type) {
	case ETHERNET_QAV_PARAM_TYPE_STATUS:
		WRITE_BIT(cfg->cbs.enabled, q, param->enabled);
		break;
	case ETHERNET_QAV_PARAM_TYPE_IDLE_SLOPE:
		cfg->cbs.idle_slope[q] = param->idle_slope;
		cfg->cbs.bandwidth[q] = 0U;
		break;
	case ETHERNET_QAV_PARAM_TYPE_DELTA_BANDWIDTH:
		cfg->cbs.idle_slope[q] = 0U;
		cfg->cbs.bandwidth[q] = (uint8_t)param->delta_bandwidth;
		break;
	default:
		break;
	}
}

static int eth_renesas_ra_cbs_get(const struct eth_renesas_ra_shaper *sh,
				  struct ethernet_qav_param *param)
{
	const struct eth_renesas_ra_shaper_zephyr_cfg *cfg = &sh->zephyr_cfg;
	uint8_t q;

	if ((param->queue_id < 0) || (param->queue_id >= NET_TC_TX_COUNT)) {
		return -EINVAL;
	}

	q = (uint8_t)param->queue_id;

	switch (param->type) {
	case ETHERNET_QAV_PARAM_TYPE_STATUS:
		param->enabled = (cfg->cbs.enabled & BIT(q)) != 0U;
		break;
	case ETHERNET_QAV_PARAM_TYPE_IDLE_SLOPE:
		param->idle_slope = cfg->cbs.idle_slope[q];
		break;
	case ETHERNET_QAV_PARAM_TYPE_OPER_IDLE_SLOPE:
		param->oper_idle_slope = sh->link_up ? sh->oper_idle_slope[q] : 0U;
		break;
	case ETHERNET_QAV_PARAM_TYPE_DELTA_BANDWIDTH:
		param->delta_bandwidth = cfg->cbs.bandwidth[q];
		break;
	case ETHERNET_QAV_PARAM_TYPE_TRAFFIC_CLASS:
		param->traffic_class = q;
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}
#endif /* CONFIG_ETH_RENESAS_RA_QAV */

/*
 * Checks one TAS or CBS parameter on its own. The settings as a whole are checked when the
 * register values are calculated.
 */
static int eth_renesas_ra_shaper_param_check(const struct eth_renesas_ra_shaper *sh,
					     enum ethernet_config_type type,
					     const struct ethernet_config *config)
{
	switch (type) {
#if defined(CONFIG_ETH_RENESAS_RA_QBV)
	case ETHERNET_CONFIG_TYPE_QBV_PARAM: {
		const struct ethernet_qbv_param *param = &config->qbv_param;
		uint64_t cycle_time;

		if (sh->ptp_clock == NULL) {
			return -ENOTSUP;
		}

		switch (param->type) {
		case ETHERNET_QBV_PARAM_TYPE_STATUS:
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
			break;
		case ETHERNET_QBV_PARAM_TYPE_GATE_CONTROL_LIST_LEN:
			if (param->gate_control_list_len > CONFIG_ETH_RENESAS_RA_QBV_GCL_LEN) {
				return -EINVAL;
			}
			break;
		case ETHERNET_QBV_PARAM_TYPE_GATE_CONTROL_LIST:
			if (param->gate_control.row >= CONFIG_ETH_RENESAS_RA_QBV_GCL_LEN) {
				return -EINVAL;
			}

			if (param->gate_control.operation != ETHERNET_SET_GATE_STATE) {
				return -ENOTSUP;
			}
			break;
		default:
			return -ENOTSUP;
		}
		break;
	}
#endif /* CONFIG_ETH_RENESAS_RA_QBV */
#if defined(CONFIG_ETH_RENESAS_RA_QAV)
	case ETHERNET_CONFIG_TYPE_QAV_PARAM: {
		const struct ethernet_qav_param *param = &config->qav_param;

		if ((param->queue_id < 0) || (param->queue_id >= NET_TC_TX_COUNT)) {
			return -EINVAL;
		}

		switch (param->type) {
		case ETHERNET_QAV_PARAM_TYPE_STATUS:
		case ETHERNET_QAV_PARAM_TYPE_IDLE_SLOPE:
			break;
		case ETHERNET_QAV_PARAM_TYPE_DELTA_BANDWIDTH:
			if (param->delta_bandwidth > ETH_CBS_PERCENT_MAX) {
				return -EINVAL;
			}
			break;
		default:
			return -ENOTSUP;
		}
		break;
	}
#endif /* CONFIG_ETH_RENESAS_RA_QAV */
	default:
		return -ENOTSUP;
	}

	return 0;
}

static void eth_renesas_ra_shaper_disable(struct eth_renesas_ra_shaper *sh)
{
#if defined(CONFIG_ETH_RENESAS_RA_QBV)
	eth_renesas_ra_tas_disable(r_rmac_etha_reg(sh->channel));
#endif /* CONFIG_ETH_RENESAS_RA_QBV */
#if defined(CONFIG_ETH_RENESAS_RA_QAV)
	eth_renesas_ra_cbs_disable(sh);
#endif /* CONFIG_ETH_RENESAS_RA_QAV */
}

static int eth_renesas_ra_shaper_write(struct eth_renesas_ra_shaper *sh,
				       const struct eth_renesas_ra_shaper_zephyr_cfg *cfg,
				       struct eth_renesas_ra_shaper_hw_cfg *hw_cfg)
{
	int ret = 0;

#if defined(CONFIG_ETH_RENESAS_RA_QBV)
	if (cfg->tas.enabled) {
		ret = eth_renesas_ra_tas_write(sh, cfg, &hw_cfg->tas_cfg);
	} else {
		eth_renesas_ra_tas_disable(r_rmac_etha_reg(sh->channel));
	}
#else
	ARG_UNUSED(cfg);
#endif /* CONFIG_ETH_RENESAS_RA_QBV */
#if defined(CONFIG_ETH_RENESAS_RA_QAV)
	if (ret == 0) {
		ret = eth_renesas_ra_cbs_write(sh, &hw_cfg->credit_cfg);
	}

	if (ret == 0) {
		memcpy(sh->oper_idle_slope, hw_cfg->idle_slope, sizeof(sh->oper_idle_slope));
	}
#endif /* CONFIG_ETH_RENESAS_RA_QAV */

	if (ret != 0) {
		LOG_ERR("Shaper registers partly written, err=%d", ret);
	}

	return ret;
}

/*
 * Stores cfg and when the link up,write down to the hardwar. While TAS is
 * disabled, the TAS values in hw_cfg stay 0, so CBS is calculated without a schedule.
 */
static int eth_renesas_ra_shaper_update(struct eth_renesas_ra_shaper *sh,
					const struct eth_renesas_ra_shaper_zephyr_cfg *cfg)
{
	struct eth_renesas_ra_shaper_hw_cfg hw_cfg = {0};
	int ret = 0;

	if (sh->link_up) {
#if defined(CONFIG_ETH_RENESAS_RA_QBV)
		if (cfg->tas.enabled) {
			ret = eth_renesas_ra_tas_calc(sh, cfg, &hw_cfg);
		}
#endif /* CONFIG_ETH_RENESAS_RA_QBV */
#if defined(CONFIG_ETH_RENESAS_RA_QAV)
		if (ret == 0) {
			ret = eth_renesas_ra_cbs_calc(sh, cfg, &hw_cfg);
		}
#endif /* CONFIG_ETH_RENESAS_RA_QAV */

		if (ret == 0) {
			ret = eth_renesas_ra_shaper_write(sh, cfg, &hw_cfg);
		}

		if (ret != 0) {
			return ret;
		}
	}

	sh->zephyr_cfg = *cfg;

	return 0;
}

void eth_renesas_ra_shaper_clk_set_rate(uint32_t eswclk_rate)
{
	eswm_clk_rate = eswclk_rate;
#if defined(CONFIG_ETH_RENESAS_RA_QBV)
	eswm_clk_period = DIV_ROUND_UP(NSEC_PER_SEC, eswclk_rate);
#endif /* CONFIG_ETH_RENESAS_RA_QBV */
}

void eth_renesas_ra_shaper_init(struct eth_renesas_ra_shaper *sh, ether_switch_ctrl_t *switch_ctrl,
				uint8_t channel, const struct device *ptp_clock, uint8_t ptp_timer)
{
	sh->switch_ctrl = switch_ctrl;
	sh->channel = channel;
#if defined(CONFIG_ETH_RENESAS_RA_QBV)
	sh->ptp_clock = ptp_clock;
	sh->ptp_timer = ptp_timer;
#else
	ARG_UNUSED(ptp_clock);
	ARG_UNUSED(ptp_timer);
#endif /* CONFIG_ETH_RENESAS_RA_QBV */
}

void eth_renesas_ra_shaper_link_config(struct eth_renesas_ra_shaper *sh, enum phy_link_speed speed)
{
#if defined(CONFIG_ETH_RENESAS_RA_QBV)
	struct eth_renesas_ra_tas_timing timing;

	if (eth_renesas_ra_tas_timing_get(speed, &timing) == 0) {
		r_rmac_etha_reg(sh->channel)->EATASHCC = eth_renesas_ra_tas_jitter_calc(&timing);
	}
#endif /* CONFIG_ETH_RENESAS_RA_QBV */

	sh->link_speed = speed;
}

void eth_renesas_ra_shaper_link_up(struct eth_renesas_ra_shaper *sh)
{
	int ret;

	sh->link_up = true;

	ret = eth_renesas_ra_shaper_update(sh, &sh->zephyr_cfg);
	if (ret != 0) {
		LOG_ERR("TAS and CBS disabled, settings do not fit the link, err=%d", ret);
		eth_renesas_ra_shaper_disable(sh);
	}
}

void eth_renesas_ra_shaper_link_down(struct eth_renesas_ra_shaper *sh)
{
	sh->link_up = false;
}

enum ethernet_hw_caps eth_renesas_ra_shaper_caps_get(const struct eth_renesas_ra_shaper *sh)
{
	enum ethernet_hw_caps caps = 0;

#if defined(CONFIG_ETH_RENESAS_RA_QBV)
	if (sh->ptp_clock != NULL) {
		caps |= ETHERNET_QBV;
	}
#else
	ARG_UNUSED(sh);
#endif /* CONFIG_ETH_RENESAS_RA_QBV */
#if defined(CONFIG_ETH_RENESAS_RA_QAV)
	caps |= ETHERNET_QAV | ETHERNET_PRIORITY_QUEUES;
#endif /* CONFIG_ETH_RENESAS_RA_QAV */

	return caps;
}

int eth_renesas_ra_shaper_set_config(struct eth_renesas_ra_shaper *sh,
				     enum ethernet_config_type type,
				     const struct ethernet_config *config)
{
	struct eth_renesas_ra_shaper_zephyr_cfg cfg;
	int ret;

	ret = eth_renesas_ra_shaper_param_check(sh, type, config);
	if (ret != 0) {
		return ret;
	}

	cfg = sh->zephyr_cfg;

	switch (type) {
#if defined(CONFIG_ETH_RENESAS_RA_QBV)
	case ETHERNET_CONFIG_TYPE_QBV_PARAM:
		eth_renesas_ra_tas_store(&cfg, &config->qbv_param);
		break;
#endif /* CONFIG_ETH_RENESAS_RA_QBV */
#if defined(CONFIG_ETH_RENESAS_RA_QAV)
	case ETHERNET_CONFIG_TYPE_QAV_PARAM:
		eth_renesas_ra_cbs_store(&cfg, &config->qav_param);
		break;
#endif /* CONFIG_ETH_RENESAS_RA_QAV */
	default:
		break;
	}

	return eth_renesas_ra_shaper_update(sh, &cfg);
}

int eth_renesas_ra_shaper_get_config(const struct eth_renesas_ra_shaper *sh,
				     enum ethernet_config_type type,
				     struct ethernet_config *config)
{
	int ret = -ENOTSUP;

	switch (type) {
#if defined(CONFIG_ETH_RENESAS_RA_QBV)
	case ETHERNET_CONFIG_TYPE_QBV_PARAM:
		if (sh->ptp_clock != NULL) {
			ret = eth_renesas_ra_tas_get(&sh->zephyr_cfg, &config->qbv_param);
		}
		break;
#endif /* CONFIG_ETH_RENESAS_RA_QBV */
#if defined(CONFIG_ETH_RENESAS_RA_QAV)
	case ETHERNET_CONFIG_TYPE_QAV_PARAM:
		ret = eth_renesas_ra_cbs_get(sh, &config->qav_param);
		break;
	case ETHERNET_CONFIG_TYPE_PRIORITY_QUEUES_NUM:
		config->priority_queues_num = NET_TC_TX_COUNT;
		ret = 0;
		break;
#endif /* CONFIG_ETH_RENESAS_RA_QAV */
	default:
		break;
	}

	return ret;
}
