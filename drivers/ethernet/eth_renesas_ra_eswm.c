/*
 * Copyright (c) 2025 Renesas Electronics Corporation
 * SPDX-License-Identifier: Apache-2.0
 */

#include <soc.h>
#include <errno.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/irq.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/logging/log.h>
#include "r_layer3_switch.h"
#include "eth_renesas_ra_eswm.h"
#include "eth.h"


LOG_MODULE_DECLARE(eth_renesas_ra, CONFIG_ETHERNET_LOG_LEVEL);

struct eswm_renesas_ra_data {
	layer3_switch_instance_ctrl_t *fsp_ctrl;
	ether_switch_cfg_t *fsp_cfg;
	/* Ports that are members of the offloaded bridge */
	uint32_t bridge_port_mask;
	/* Member ports that currently forward in hardware */
	uint32_t fwd_port_mask;
	/* Ports with hardware learning in the last programmed MAC table */
	uint32_t learn_port_mask;
	bool table_configured;
	struct net_if *offload_br;
};

struct eswm_renesas_ra_config {
	const struct device *gwcaclk_dev;
	const struct device *pclk_dev;
	const struct device *eswclk_dev;
	const struct device *eswphyclk_dev;
	const struct device *ethphyclk_dev;
	struct clock_control_ra_subsys_cfg pclk_subsys;
	struct clock_control_ra_subsys_cfg ethphyclk_subsys;
	const bool ethphyclk_enable;
	const struct pinctrl_dev_config *pin_cfg;
	void (*en_irq)(void);
};

#define ETHPHYCLK_25MHZ MHZ(25)
#define ETHPHYCLK_50MHZ MHZ(50)

static void eth_switch_cb(ether_switch_callback_args_t *args)
{
	ARG_UNUSED(args);
}

static int renesas_ra_eswm_init(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, renesas_ra_eswm);

	struct eswm_renesas_ra_data *data = dev->data;
	const struct eswm_renesas_ra_config *config = dev->config;
	uint32_t gwcaclk, pclk, eswclk, eswphyclk, ethphyclk, phy_ref_rate;
	fsp_err_t fsp_err = FSP_SUCCESS;
	int ret = 0;

	clock_control_get_rate(config->gwcaclk_dev, NULL, &gwcaclk);
	clock_control_get_rate(config->pclk_dev, NULL, &pclk);
	clock_control_get_rate(config->eswclk_dev, NULL, &eswclk);
	clock_control_get_rate(config->eswphyclk_dev, NULL, &eswphyclk);
	clock_control_get_rate(config->ethphyclk_dev, NULL, &ethphyclk);

	if (config->ethphyclk_enable) {
		clock_control_get_rate(config->ethphyclk_dev, NULL, &phy_ref_rate);
		if (phy_ref_rate != ETHPHYCLK_25MHZ && phy_ref_rate != ETHPHYCLK_50MHZ) {
			LOG_DBG("Internal PHY clock %d differ from 25/50 MHz", phy_ref_rate);
		}
	}

	if ((gwcaclk * 1.5 < eswclk) || (eswclk <= pclk) || (gwcaclk <= pclk)) {
		LOG_ERR("ESWM clock invalid");
		return -EIO;
	}

	fsp_err = R_LAYER3_SWITCH_Open(data->fsp_ctrl, data->fsp_cfg);
	if (fsp_err != FSP_SUCCESS) {
		LOG_ERR("ESWM open failed, err=%d", fsp_err);
		return -EIO;
	}

	if (config->ethphyclk_enable) {
		ret = pinctrl_apply_state(config->pin_cfg, PINCTRL_STATE_DEFAULT);
		if (ret) {
			return ret;
		}

		ret = clock_control_on(config->ethphyclk_dev,
				       (clock_control_subsys_t)&config->ethphyclk_subsys);
		if (ret) {
			LOG_DBG("failed to start eth phy clock, err=%d", ret);
		}
	} else {
		(void)clock_control_off(config->ethphyclk_dev,
					(clock_control_subsys_t)&config->ethphyclk_subsys);
	}

	config->en_irq();

	return 0;
}

#define DT_DRV_COMPAT renesas_ra_eswm

#define ETH_USE_INTERNAL_PHY_CLK(id)                                                               \
	UTIL_AND(DT_NODE_HAS_COMPAT(id, renesas_ra_ethernet_rmac),                                 \
		 DT_ENUM_HAS_VALUE(id, phy_clock_type, internal))

PINCTRL_DT_INST_DEFINE(0);

extern void layer3_switch_gwdi_isr(void);

static void renesas_ra_eswm_init_irq(void)
{
	R_ICU->IELSR_b[DT_INST_IRQ_BY_NAME(0, gwdi, irq)].IELS =
		BSP_PRV_IELS_ENUM(EVENT_ETHER_GWDI0);
	BSP_ASSIGN_EVENT_TO_CURRENT_CORE(BSP_PRV_IELS_ENUM(EVENT_ETHER_GWDI0));
	IRQ_CONNECT(DT_INST_IRQ_BY_NAME(0, gwdi, irq), DT_INST_IRQ_BY_NAME(0, gwdi, priority),
		    layer3_switch_gwdi_isr, DEVICE_DT_INST_GET(0), 0);
	irq_enable(DT_INST_IRQ_BY_NAME(0, gwdi, irq));
}

static layer3_switch_extended_cfg_t eswm_ext_cfg = {
	.p_ether_phy_instances = {NULL, NULL},
	.fowarding_target_port_masks = {LAYER3_SWITCH_PORT_BITMASK_PORT2,
					LAYER3_SWITCH_PORT_BITMASK_PORT2},
};

static layer3_switch_instance_ctrl_t eswm_ctrl = {0};

static ether_switch_cfg_t eswm_cfg = {
	.channel = 0,
	.p_extend = &eswm_ext_cfg,
	.p_callback = &eth_switch_cb,
	.p_context = (void *)DEVICE_DT_INST_GET(0),
	.irq = DT_INST_IRQ_BY_NAME(0, gwdi, irq),
	.ipl = DT_INST_IRQ_BY_NAME(0, gwdi, priority),
};

ether_switch_instance_t eswm_inst = {
	.p_ctrl = (ether_switch_ctrl_t *)&eswm_ctrl,
	.p_cfg = (ether_switch_cfg_t *)&eswm_cfg,
	.p_api = (ether_switch_api_t *)&g_ether_switch_on_layer3_switch,
};

static struct eswm_renesas_ra_data eswm_data = {
	.fsp_ctrl = &eswm_ctrl,
	.fsp_cfg = &eswm_cfg,
};

static const struct eswm_renesas_ra_config eswm_config = {
	.gwcaclk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(0, gwcaclk)),
	.pclk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(0, pclk)),
	.eswclk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(0, eswclk)),
	.eswphyclk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(0, eswphyclk)),
	.ethphyclk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(0, ethphyclk)),
	.pclk_subsys.mstp = (uint32_t)DT_INST_CLOCKS_CELL_BY_NAME(0, pclk, mstp),
	.pclk_subsys.stop_bit = DT_INST_CLOCKS_CELL_BY_NAME(0, pclk, stop_bit),
	.ethphyclk_subsys.mstp = (uint32_t)DT_INST_CLOCKS_CELL_BY_NAME(0, ethphyclk, mstp),
	.ethphyclk_subsys.stop_bit = DT_INST_CLOCKS_CELL_BY_NAME(0, ethphyclk, stop_bit),
	.ethphyclk_enable =
		DT_INST_FOREACH_CHILD_STATUS_OKAY_SEP(0, ETH_USE_INTERNAL_PHY_CLK, (||)),
	.pin_cfg = PINCTRL_DT_INST_DEV_CONFIG_GET(0),
	.en_irq = renesas_ra_eswm_init_irq,
};

DEVICE_DT_INST_DEFINE(0, renesas_ra_eswm_init, NULL, &eswm_data, &eswm_config, POST_KERNEL,
		      CONFIG_ETH_INIT_PRIORITY, NULL);

#if defined(CONFIG_ETH_RENESAS_RA_HW_BRIDGE)

/* FWPBFC[ch] controls the flood destination for frames whose destination MAC
 * is not yet in the hardware table.  Stride between registers is 0x10.
 */
#define RMAC_BRIDGE_FWPBFC_OFFSET 0x10U

static void rmac_bridge_set_flood_mask(uint8_t ch, uint32_t port_mask)
{
	volatile uint32_t *fwpbfc = (volatile uint32_t *)((uintptr_t)&R_MFWD->FWPBFC0 +
							  (ch * RMAC_BRIDGE_FWPBFC_OFFSET));

	*fwpbfc = R_MFWD_FWPBFC0_PBDV_Msk & port_mask;
}

static K_MUTEX_DEFINE(rmac_bridge_lock);

/* ConfigureTable resets the MAC table, so only call it when the set of ports
 * with hardware learning changes.
 */
static int rmac_bridge_configure_learning(struct eswm_renesas_ra_data *eswm, uint32_t mask)
{
	layer3_switch_table_cfg_t tbl_cfg = {
		.p_table                    = NULL,
		.unsecure_entry_maximum_num = CONFIG_ETH_RENESAS_RA_HW_BRIDGE_MAC_TABLE_SIZE,
		.mac_entry_aging_enable     = true,
		.mac_entry_aging_time_sec   = CONFIG_ETH_RENESAS_RA_HW_BRIDGE_MAC_AGING_TIME,
		.vlan_mode                  = LAYER3_SWITCH_VLAN_MODE_NO_VLAN,
	};

	if (eswm->table_configured && eswm->learn_port_mask == mask) {
		return 0;
	}

	for (int p = 0; p <= BSP_FEATURE_ETHER_NUM_CHANNELS; p++) {
		bool bridged = !!(mask & BIT(p));

		tbl_cfg.port_cfg_list[p] = (layer3_switch_forwarding_port_cfg_t){
			.mac_table_enable             = bridged,
			.mac_hardware_learning_enable = bridged,
			.mac_reject_unknown           = false,
			.vlan_table_enable            = false,
		};
	}

	if (R_LAYER3_SWITCH_ConfigureTable(eswm->fsp_ctrl, &tbl_cfg) != FSP_SUCCESS) {
		return -EIO;
	}

	eswm->learn_port_mask = mask;
	eswm->table_configured = true;

	return 0;
}

/* Program the switch from the bridge state: hardware learning on the
 * forwarding ports, and flooding of unknown-destination frames to the other
 * forwarding ports plus the CPU. The flooding bootstraps hardware learning:
 * the partner port sees the frame, learns the source MAC, and known-unicast
 * traffic is then switched in hardware without CPU involvement.
 */
static int rmac_bridge_apply(struct eswm_renesas_ra_data *eswm)
{
	uint32_t fwd = eswm->fwd_port_mask;
	int ret;

	ret = rmac_bridge_configure_learning(eswm, fwd);
	if (ret < 0) {
		return ret;
	}

	for (uint8_t ch = 0; ch < BSP_FEATURE_ETHER_NUM_CHANNELS; ch++) {
		uint32_t flood = LAYER3_SWITCH_PORT_BITMASK_PORT2;

		if ((fwd & BIT(ch)) != 0) {
			flood |= fwd & ~BIT(ch);
		}

		rmac_bridge_set_flood_mask(ch, flood);
	}

	return 0;
}

int renesas_ra_eswm_bridge_setif(const struct device *eswm_dev, uint8_t ch,
				  struct net_if *br, bool add)
{
	struct eswm_renesas_ra_data *eswm = eswm_dev->data;
	int ret = 0;

	k_mutex_lock(&rmac_bridge_lock, K_FOREVER);

	if (add) {
		if (eswm->offload_br != NULL && eswm->offload_br != br) {
			LOG_ERR("ESWM already bound to a different bridge");
			ret = -EBUSY;
		} else {
			eswm->offload_br = br;
			eswm->bridge_port_mask |= BIT(ch);
		}
	} else {
		eswm->bridge_port_mask &= ~BIT(ch);
		eswm->fwd_port_mask &= ~BIT(ch);
		if (eswm->bridge_port_mask == 0) {
			eswm->offload_br = NULL;
		}
		ret = rmac_bridge_apply(eswm);
	}

	k_mutex_unlock(&rmac_bridge_lock);

	return ret;
}

int renesas_ra_eswm_bridge_setfwd(const struct device *eswm_dev, uint8_t ch,
				   struct net_if *br, bool start)
{
	struct eswm_renesas_ra_data *eswm = eswm_dev->data;
	int ret = 0;

	ARG_UNUSED(br);

	k_mutex_lock(&rmac_bridge_lock, K_FOREVER);

	if (start) {
		if ((eswm->bridge_port_mask & BIT(ch)) == 0) {
			ret = -EINVAL;
		} else {
			eswm->fwd_port_mask |= BIT(ch);
		}
	} else {
		/* Only stop forwarding, the port stays a bridge member */
		eswm->fwd_port_mask &= ~BIT(ch);
	}

	if (ret == 0) {
		ret = rmac_bridge_apply(eswm);
	}

	k_mutex_unlock(&rmac_bridge_lock);

	return ret;
}

int renesas_ra_eswm_bridge_fdb_dump(const struct device *eswm_dev,
				    void (*cb)(const uint8_t *mac, uint32_t port_mask,
					      bool dynamic, void *user_data),
				    void *user_data)
{
	/* GetTable writes through the MAC pointers of each entry, so they must
	 * point to valid buffers before the call. It does not use
	 * mac_list_length as a limit: it reads every slot of the hardware table
	 * and appends each entry found. The arrays must therefore hold as many
	 * entries as the table can, which is the size configured in
	 * rmac_bridge_configure_learning().
	 */
	static layer3_switch_table_entry_t entries[CONFIG_ETH_RENESAS_RA_HW_BRIDGE_MAC_TABLE_SIZE];
	static uint8_t dst_mac[CONFIG_ETH_RENESAS_RA_HW_BRIDGE_MAC_TABLE_SIZE][NET_ETH_ADDR_LEN];
	static uint8_t src_mac[CONFIG_ETH_RENESAS_RA_HW_BRIDGE_MAC_TABLE_SIZE][NET_ETH_ADDR_LEN];
	struct eswm_renesas_ra_data *eswm = eswm_dev->data;
	layer3_switch_table_t tbl = {0};
	int ret = 0;

	k_mutex_lock(&rmac_bridge_lock, K_FOREVER);

	/* GetTable fills only the buffer matching the type of each entry, so
	 * clear both to tell them apart afterwards.
	 */
	memset(dst_mac, 0, sizeof(dst_mac));
	memset(src_mac, 0, sizeof(src_mac));

	for (int i = 0; i < ARRAY_SIZE(entries); i++) {
		entries[i].target_frame.p_destination_mac_address = dst_mac[i];
		entries[i].target_frame.p_source_mac_address = src_mac[i];
	}

	tbl.p_mac_entry_list = entries;

	if (R_LAYER3_SWITCH_GetTable(eswm->fsp_ctrl, &tbl) != FSP_SUCCESS) {
		ret = -EIO;
		goto out;
	}

	for (uint32_t i = 0; i < tbl.mac_list_length; i++) {
		/* Hardware learning creates source-match entries, static
		 * entries use destination-match.
		 */
		const uint8_t *mac = net_eth_is_addr_unspecified((struct net_eth_addr *)src_mac[i])
					     ? dst_mac[i]
					     : src_mac[i];

		cb(mac, entries[i].entry_cfg.destination_ports,
		   entries[i].entry_cfg.mac.dinamic_entry, user_data);
	}

out:
	k_mutex_unlock(&rmac_bridge_lock);

	return ret;
}

#endif /* CONFIG_ETH_RENESAS_RA_HW_BRIDGE */
