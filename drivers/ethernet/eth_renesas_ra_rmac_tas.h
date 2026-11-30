/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* Time-aware shaper (802.1Qbv) of the Renesas RA ESWM Ethernet ports */

#ifndef ZEPHYR_DRIVERS_ETHERNET_ETH_RENESAS_RA_RMAC_TAS_H_
#define ZEPHYR_DRIVERS_ETHERNET_ETH_RENESAS_RA_RMAC_TAS_H_

#include <stdbool.h>
#include <stdint.h>
#include <soc.h>
#include <zephyr/device.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/phy.h>
#include <zephyr/sys/util.h>
#include "r_layer3_switch.h"

/* TAS RAM entries, when TAS is disabled while it is configured */
#define ETH_TAS_ENTRY_MAX 247U

#define ETH_TAS_ENTRY_NUM                                                                          \
	MIN(ETH_TAS_ENTRY_MAX,                                                                     \
	    BSP_FEATURE_ESWM_ETHA_IPV_QUEUE_NUM * CONFIG_ETH_RENESAS_RA_QBV_GCL_LEN)

struct eth_renesas_ra_tas_row {
	uint32_t interval;
	/* Bit n set: gate n is open */
	uint8_t gates;
};

/* Qbv schedule and TAS state of a port */
struct eth_renesas_ra_tas {
	struct eth_renesas_ra_tas_row rows[CONFIG_ETH_RENESAS_RA_QBV_GCL_LEN];
	layer3_switch_tas_entry_t entries[ETH_TAS_ENTRY_NUM];
	ether_switch_ctrl_t *switch_ctrl;
	const struct device *ptp_clock;
	uint64_t base_time;
	uint32_t cycle_time;
	enum phy_link_speed link_speed;
	uint16_t len;
	uint8_t channel;
	uint8_t ptp_timer;
	bool enabled;
};

void eth_renesas_ra_tas_clk_set_rate(uint32_t eswclk_rate);

void eth_renesas_ra_tas_init(struct eth_renesas_ra_tas *tas, ether_switch_ctrl_t *switch_ctrl,
			     uint8_t channel, const struct device *ptp_clock, uint8_t ptp_timer);

/* At link up, with ETHA in CONFIG mode: sets the TAS calibration for the link speed */
void eth_renesas_ra_tas_link_config(struct eth_renesas_ra_tas *tas, enum phy_link_speed speed);

/* At link up, with ETHA in OPERATION mode: starts or stops the schedule */
int eth_renesas_ra_tas_update(struct eth_renesas_ra_tas *tas);

int eth_renesas_ra_tas_set(struct eth_renesas_ra_tas *tas, const struct ethernet_qbv_param *param,
			   bool link_up);

int eth_renesas_ra_tas_get(const struct eth_renesas_ra_tas *tas,
			   struct ethernet_qbv_param *param);

#endif /* ZEPHYR_DRIVERS_ETHERNET_ETH_RENESAS_RA_RMAC_TAS_H_ */
