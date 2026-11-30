/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Time-aware shaper (TAS, 802.1Qbv) and credit-based shaper (CBS, 802.1Qav) of the Renesas RA
 * ESWM Ethernet ports. CBS credit is earned only while the TAS gate is open, so CBS depends on
 * the TAS schedule.
 */

#ifndef ZEPHYR_DRIVERS_ETHERNET_ETH_RENESAS_RA_RMAC_SHAPER_H_
#define ZEPHYR_DRIVERS_ETHERNET_ETH_RENESAS_RA_RMAC_SHAPER_H_

#include <stdbool.h>
#include <stdint.h>
#include <soc.h>
#include <zephyr/device.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/phy.h>
#include <zephyr/sys/util.h>
#include "r_layer3_switch.h"

#if defined(CONFIG_ETH_RENESAS_RA_QBV)
/* TAS RAM entries available when TAS is configured while disabled */
#define ETH_TAS_ENTRY_MAX 247U

#define ETH_TAS_ENTRY_NUM                                                                          \
	MIN(ETH_TAS_ENTRY_MAX,                                                                     \
	    BSP_FEATURE_ESWM_ETHA_IPV_QUEUE_NUM * CONFIG_ETH_RENESAS_RA_QBV_GCL_LEN)

struct eth_renesas_ra_tas_row {
	uint32_t interval;
	uint8_t gates;
};
#endif /* CONFIG_ETH_RENESAS_RA_QBV */

/* TAS and CBS parameters set by the application */
struct eth_renesas_ra_shaper_zephyr_cfg {
#if defined(CONFIG_ETH_RENESAS_RA_QAV)
	/* Traffic class n uses queue n */
	struct {
		/* Idle slope in bit/s, 0 when the queue uses a bandwidth share */
		uint32_t idle_slope[NET_TC_TX_COUNT];
		/* Bandwidth share in %, used when the idle slope is 0 */
		uint8_t bandwidth[NET_TC_TX_COUNT];
		/* Bit n set: queue n is shaped */
		uint8_t enabled;
	} cbs;
#endif /* CONFIG_ETH_RENESAS_RA_QAV */
#if defined(CONFIG_ETH_RENESAS_RA_QBV)
	struct {
		struct eth_renesas_ra_tas_row rows[CONFIG_ETH_RENESAS_RA_QBV_GCL_LEN];
		uint64_t base_time;
		uint32_t cycle_time;
		uint16_t len;
		bool enabled;
	} tas;
#endif /* CONFIG_ETH_RENESAS_RA_QBV */
};

/* Shapers of a port */
struct eth_renesas_ra_shaper {
	struct eth_renesas_ra_shaper_zephyr_cfg zephyr_cfg;
#if defined(CONFIG_ETH_RENESAS_RA_QBV)
	/* TAS entries of the last calculation */
	layer3_switch_tas_entry_t tas_entries[ETH_TAS_ENTRY_NUM];
	const struct device *ptp_clock;
	uint8_t ptp_timer;
#endif /* CONFIG_ETH_RENESAS_RA_QBV */
#if defined(CONFIG_ETH_RENESAS_RA_QAV)
	/* Idle slope in bit/s written for each queue, 0 when not shaped */
	uint32_t oper_idle_slope[NET_TC_TX_COUNT];
#endif /* CONFIG_ETH_RENESAS_RA_QAV */
	ether_switch_ctrl_t *switch_ctrl;
	enum phy_link_speed link_speed;
	uint8_t channel;
	bool link_up;
};

/* All functions except eth_renesas_ra_shaper_clk_set_rate() are called with the link lock held */

void eth_renesas_ra_shaper_clk_set_rate(uint32_t eswclk_rate);

/* ptp_clock is NULL if the port has no gPTP timer. TAS is then not supported. */
void eth_renesas_ra_shaper_init(struct eth_renesas_ra_shaper *sh, ether_switch_ctrl_t *switch_ctrl,
				uint8_t channel, const struct device *ptp_clock, uint8_t ptp_timer);

/* Called at link up with ETHA in CONFIG mode */
void eth_renesas_ra_shaper_link_config(struct eth_renesas_ra_shaper *sh, enum phy_link_speed speed);

/* Called at link up with ETHA in OPERATION mode */
void eth_renesas_ra_shaper_link_up(struct eth_renesas_ra_shaper *sh);

void eth_renesas_ra_shaper_link_down(struct eth_renesas_ra_shaper *sh);

enum ethernet_hw_caps eth_renesas_ra_shaper_caps_get(const struct eth_renesas_ra_shaper *sh);

/* Returns -ENOTSUP for a configuration type that is not a shaper setting */
int eth_renesas_ra_shaper_set_config(struct eth_renesas_ra_shaper *sh,
				     enum ethernet_config_type type,
				     const struct ethernet_config *config);

/* Returns -ENOTSUP for a configuration type that is not a shaper setting */
int eth_renesas_ra_shaper_get_config(const struct eth_renesas_ra_shaper *sh,
				     enum ethernet_config_type type,
				     struct ethernet_config *config);

#endif /* ZEPHYR_DRIVERS_ETHERNET_ETH_RENESAS_RA_RMAC_SHAPER_H_ */
