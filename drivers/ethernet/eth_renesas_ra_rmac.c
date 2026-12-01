/*
 * Copyright (c) 2025 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <soc.h>
#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/irq.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/ethernet.h>
#include <ethernet/eth_stats.h>
#include "eth_renesas_ra_rmac.h"
#if defined(CONFIG_ETH_RENESAS_RA_QBV)
#include "eth_renesas_ra_rmac_tas.h"
#endif /* CONFIG_ETH_RENESAS_RA_QBV */
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/net/phy.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>
#include "r_rmac.h"
#include "r_layer3_switch.h"
#include "eth.h"

#if defined(CONFIG_ETH_RENESAS_RA_PTP)
#include <zephyr/drivers/ptp_clock.h>
#endif /* CONFIG_ETH_RENESAS_RA_PTP */

LOG_MODULE_REGISTER(eth_renesas_ra, CONFIG_ETHERNET_LOG_LEVEL);

/* At this time , HAL only support single descriptor, set fixed buffer length */
#define ETH_BUF_SIZE (1536)

#if defined(CONFIG_NOCACHE_MEMORY)
#define __eth_renesas_desc __nocache __aligned(32)
#define __eth_renesas_buf  __nocache __aligned(32)
#else /* CONFIG_NOCACHE_MEMORY */
#define __eth_renesas_desc
#define __eth_renesas_buf
#endif /* CONFIG_NOCACHE_MEMORY */

#define ETHPHYCLK_25MHZ MHZ(25)
#define ETHPHYCLK_50MHZ MHZ(50)

#define NET_BUF_TIMEOUT K_MSEC(100)
#define RMAC_TX_TIMEOUT K_MSEC(1)

/* ETHA TX queues, one per IPV, sharing 512 descriptors */
#define ETH_ETHA_QUEUE_NUM   BSP_FEATURE_ESWM_ETHA_IPV_QUEUE_NUM
#define ETH_ETHA_QUEUE_DEPTH (512U / ETH_ETHA_QUEUE_NUM)

#if defined(CONFIG_ETH_RENESAS_RA_PTP)
/* TX timestamp queue length, including the LINKFIX descriptor */
#define ETH_TS_QUEUE_LEN (16U)
#endif /* CONFIG_ETH_RENESAS_RA_PTP */

#if defined(CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC)
/* The max number of TX frame waiting for Timestamp */
#define ETH_TS_PENDING_NUM (8U)

/* FSP numbers the TX timestamps of a port with a 7-bit TSUN */
#define ETH_TS_TSUN_MASK (0x7FU)

/* Descriptor DIE bit: writing back the descriptor raises the TSDI interrupt */
#define ETH_TS_DESC_DIE_ENABLE (1U)
#endif /* CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC */

struct eswm_renesas_ra_data {
	layer3_switch_instance_ctrl_t *fsp_ctrl;
	ether_switch_cfg_t *fsp_cfg;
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

struct eth_renesas_ra_buf_header {
	uint8_t *buf;
};

struct eth_renesas_ra_data {
	struct net_if *iface;
	uint8_t mac_addr[NET_ETH_ADDR_LEN];
	/* DMA buffer header */
	struct eth_renesas_ra_buf_header *tx_buf_header;
	uint8_t tx_buf_idx;
	uint8_t tx_buf_num;
	struct k_thread rx_thread;

	K_KERNEL_STACK_MEMBER(rx_thread_stack, CONFIG_ETH_RENESAS_RA_RX_THREAD_STACK_SIZE);
	struct k_sem rx_sem;
	/* Serializes TX, one TX thread per traffic class can send */
	struct k_mutex tx_lock;
#if defined(CONFIG_ETH_RENESAS_RA_USE_HW_WRITEBACK)
	struct k_sem tx_sem;
#endif
#if defined(CONFIG_NET_STATISTICS_ETHERNET)
	struct net_stats_eth stats;
#endif
	rmac_instance_ctrl_t fsp_ctrl;
	ether_cfg_t fsp_cfg;
	ether_callback_args_t fsp_cb;
	bool phy_link_up;
	/* Serializes link changes, RX filter changes and TAS changes */
	struct k_mutex link_lock;
#if defined(CONFIG_ETH_RENESAS_RA_PTP)
	rmac_timestamp_t rx_timestamp;
#endif /* CONFIG_ETH_RENESAS_RA_PTP */
#if defined(CONFIG_ETH_RENESAS_RA_QBV)
	struct eth_renesas_ra_tas tas;
#endif /* CONFIG_ETH_RENESAS_RA_QBV */
};

struct eth_renesas_ra_config {
	struct net_eth_mac_config mcfg;
	uint8_t phy_conn_type;
	const struct pinctrl_dev_config *pin_cfg;
	const struct device *phy_dev;
#if defined(CONFIG_ETH_RENESAS_RA_PTP)
	const struct device *ptp_clock;
	/* gPTP timer number of ptp_clock */
	uint8_t ptp_timer;
#endif /* CONFIG_ETH_RENESAS_RA_PTP */
};

#if defined(CONFIG_ETH_RENESAS_RA_PTP)
/* TX timestamp descriptors per gPTP timer, shared by the ports using that timer */
static layer3_switch_ts_reception_process_descriptor_t
	eth_ts_desc_array[BSP_FEATURE_ESWM_GPTP_TIMER_NUM][ETH_TS_QUEUE_LEN] __eth_renesas_desc;

BUILD_ASSERT((sizeof(eth_ts_desc_array[0]) % 32U) == 0U,
	     "TX timestamp queue size must be a multiple of 32 bytes");
#endif /* CONFIG_ETH_RENESAS_RA_PTP */

#if defined(CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC)
BUILD_ASSERT(BSP_FEATURE_ESWM_GPTP_TIMER_NUM == 2, "TSDI interrupts are set up for 2 timers");

struct eth_ts_pending {
	/* point to tx packet that need timestamp, NULL if free */
	struct net_pkt *pkt;
	/* How long to wait for ts, a newer frame may take the slot if this expires */
	uint32_t deadline;
	uint8_t port;
	uint8_t tsun;
};

struct eth_ts_ring {
	struct k_spinlock lock;
	struct k_work work;
	struct eth_ts_pending pending[ETH_TS_PENDING_NUM];
	const struct device *ptp_clock;
	IRQn_Type irq;
	uint8_t timer;
};

static struct eth_ts_ring eth_ts_rings[BSP_FEATURE_ESWM_GPTP_TIMER_NUM];
#endif /* CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC */

#if defined(CONFIG_ETH_RENESAS_RA_PTP)
static void eth_renesas_ra_tx_timestamp_release_port(const struct device *dev);
#endif /* CONFIG_ETH_RENESAS_RA_PTP */

extern void layer3_switch_gwdi_isr(void);
extern void rmac_init_buffers(rmac_instance_ctrl_t *const p_instance_ctrl);
extern void rmac_init_descriptors(rmac_instance_ctrl_t *const p_instance_ctrl);
extern void rmac_configure_reception_filter(rmac_instance_ctrl_t const *const p_instance_ctrl);
extern void r_rmac_disable_reception(rmac_instance_ctrl_t *p_instance_ctrl);
extern fsp_err_t rmac_do_link(rmac_instance_ctrl_t *const p_instance_ctrl,
			      const layer3_switch_magic_packet_detection_t mode);

/* MRAFC bits that FSP sets for promiscuous reception only */
#define ETH_MRAFC_PROMISC_ONLY                                                                     \
	(R_RMAC0_MRAFC_UCENE_Msk | R_RMAC0_MRAFC_UCENP_Msk | R_RMAC0_MRAFC_BCACE_Msk |             \
	 R_RMAC0_MRAFC_BCACP_Msk | R_RMAC0_MRAFC_NDAREE_Msk | R_RMAC0_MRAFC_NDAREP_Msk |           \
	 R_RMAC0_MRAFC_SDSFREE_Msk | R_RMAC0_MRAFC_SDSFREP_Msk | R_RMAC0_MRAFC_NSAREE_Msk |        \
	 R_RMAC0_MRAFC_NSAREP_Msk)

static void eth_renesas_ra_rx_filter_set(struct eth_renesas_ra_data *data)
{
	/* FSP leaves the promiscuous bits set when promiscuous mode is off, clear them */
	if (data->fsp_cfg.promiscuous == ETHER_PROMISCUOUS_DISABLE) {
		data->fsp_ctrl.p_reg_rmac->MRAFC &= ~ETH_MRAFC_PROMISC_ONLY;
	}

	rmac_configure_reception_filter(&data->fsp_ctrl);
}

static void eth_renesas_ra_etha_config(const struct device *dev, enum phy_link_speed speed)
{
	struct eth_renesas_ra_data *data = dev->data;
	R_ETHA0_Type *etha = r_rmac_etha_reg(data->fsp_cfg.channel);

	for (uint8_t q = 0U; q < ETH_ETHA_QUEUE_NUM; q++) {
		/* Queue depths reset to 0, a frame for a full queue is dropped */
		(&etha->EATDQDC0)[q] = ETH_ETHA_QUEUE_DEPTH;
		/* The largest frame the driver sends, TAS keeps gates open long enough for it */
		(&etha->EATMFSC0)[q] = ETH_BUF_SIZE;
	}

#if defined(CONFIG_ETH_RENESAS_RA_QBV)
	eth_renesas_ra_tas_link_config(&data->tas, speed);
#else
	ARG_UNUSED(speed);
#endif /* CONFIG_ETH_RENESAS_RA_QBV */
}

static void eth_renesas_ra_link_change(const struct device *dev, struct phy_link_state *state)
{
	struct eth_renesas_ra_data *data = dev->data;
	fsp_err_t fsp_err = FSP_SUCCESS;

	if (!state->is_up) {
		if (data->phy_link_up == true) {
			/* phy state change from up to down */
			r_rmac_disable_reception(&data->fsp_ctrl);
			data->phy_link_up = false;

			data->fsp_ctrl.link_establish_status = ETHER_LINK_ESTABLISH_STATUS_DOWN;

#if defined(CONFIG_ETH_RENESAS_RA_PTP)
			eth_renesas_ra_tx_timestamp_release_port(dev);
#endif /* CONFIG_ETH_RENESAS_RA_PTP */

			net_eth_carrier_off(data->iface);
		}
		return;
	}

	data->fsp_ctrl.link_establish_status = ETHER_LINK_ESTABLISH_STATUS_UP;

	/* Change ETHA to config mode */
	r_rmac_phy_set_operation_mode(data->fsp_cfg.channel, RENESAS_RA_ETHA_DISABLE_MODE);
	r_rmac_phy_set_operation_mode(data->fsp_cfg.channel, RENESAS_RA_ETHA_CONFIG_MODE);

	switch (state->speed) {
	case LINK_HALF_10BASE:
		__fallthrough;
	case LINK_FULL_10BASE:
		data->fsp_ctrl.p_reg_rmac->MPIC_b.LSC = RENESAS_RA_MPIC_LSC_10;
		break;
	case LINK_HALF_100BASE:
		__fallthrough;
	case LINK_FULL_100BASE:
		data->fsp_ctrl.p_reg_rmac->MPIC_b.LSC = RENESAS_RA_MPIC_LSC_100;
		break;
	case LINK_HALF_1000BASE:
		__fallthrough;
	case LINK_FULL_1000BASE:
		data->fsp_ctrl.p_reg_rmac->MPIC_b.LSC = RENESAS_RA_MPIC_LSC_1000;
		break;
	default:
		LOG_DBG("Phy link speed is not supported");
		break;
	}

#if defined(CONFIG_ETH_RENESAS_RA_PTP)
	/* RX timestamp timer, MTRC is only writable in CONFIG mode */
	data->fsp_ctrl.p_reg_rmac->MTRC_b.DTN =
		((const struct eth_renesas_ra_config *)dev->config)->ptp_timer;
#endif /* CONFIG_ETH_RENESAS_RA_PTP */

	eth_renesas_ra_etha_config(dev, state->speed);

	/* Change ETHA to operate mode */
	r_rmac_phy_set_operation_mode(data->fsp_cfg.channel, RENESAS_RA_ETHA_DISABLE_MODE);
	r_rmac_phy_set_operation_mode(data->fsp_cfg.channel, RENESAS_RA_ETHA_OPERATION_MODE);

	rmac_init_buffers(&data->fsp_ctrl);
	rmac_init_descriptors(&data->fsp_ctrl);
	eth_renesas_ra_rx_filter_set(data);

	fsp_err = rmac_do_link(&data->fsp_ctrl, LAYER3_SWITCH_MAGIC_PACKET_DETECTION_DISABLE);
	if (fsp_err != FSP_SUCCESS) {
		LOG_ERR("Link MAC failed, err=%d", fsp_err);
		return;
	}

#if defined(CONFIG_ETH_RENESAS_RA_QBV)
	/* The TAS calibration depends on the link speed */
	if (eth_renesas_ra_tas_update(&data->tas) != 0) {
		LOG_ERR("TAS schedule not started");
	}
#endif /* CONFIG_ETH_RENESAS_RA_QBV */

	net_eth_carrier_on(data->iface);
	data->phy_link_up = true;
}

static void phy_link_cb(const struct device *phy_dev, struct phy_link_state *state, void *eth_dev)
{
	const struct device *dev = eth_dev;
	struct eth_renesas_ra_data *data = dev->data;

	ARG_UNUSED(phy_dev);

	(void)k_mutex_lock(&data->link_lock, K_FOREVER);
	eth_renesas_ra_link_change(dev, state);
	(void)k_mutex_unlock(&data->link_lock);
}

static void eth_rmac_cb(ether_callback_args_t *args)
{
	struct device *eth_dev = (struct device *)args->p_context;
	struct eth_renesas_ra_data *data = eth_dev->data;

	switch (args->event) {
#if defined(CONFIG_ETH_RENESAS_RA_USE_HW_WRITEBACK)
	case ETHER_EVENT_TX_COMPLETE:
		/* tx frame written */
		k_sem_give(&data->tx_sem);
		break;
#endif
	case ETHER_EVENT_RX_MESSAGE_LOST:
	case ETHER_EVENT_RX_COMPLETE:
		/* new rx frame is ready to read */
		k_sem_give(&data->rx_sem);
		break;
	default:
		break;
	}
}

static void eth_switch_cb(ether_switch_callback_args_t *args)
{
	/* Do nothing */
	ARG_UNUSED(args);
}

static void phy_type_setting(const struct device *dev)
{
	struct eth_renesas_ra_data *data = dev->data;
	const struct eth_renesas_ra_config *config = dev->config;
	volatile uint32_t *p_miicr_register;

	/* Configure pins for MII or RMII. Set PHYMODE0 if MII is selected. */
	R_PMISC->PFENET = (uint8_t)((0 == config->phy_conn_type)
				    << (R_PMISC_PFENET_PHYMODE0_Pos + data->fsp_cfg.channel));

	/* Get pointer to a MIICRn register. */
	p_miicr_register = &(R_ESWM->MIICR0) + data->fsp_cfg.channel;

	/* Configure ESWM as MII, RMII, or RGMII. */
	switch (config->phy_conn_type) {
	case 1: /* RMII */
		*p_miicr_register = 2;
		break;

	case 3: /* RGMII */
		*p_miicr_register = (R_ESWM_MIICR0_TXCIDE_Msk | 1);

		/* Enable TXC generation.  */
		R_ESWM->MIIRR =
			R_ESWM->MIIRR | (1 << (R_ESWM_MIIRR_RGRST_Pos + data->fsp_cfg.channel));
		break;

	default:
		/* MII or GMII. */
		*p_miicr_register = 0;
		break;
	}
}

static enum ethernet_hw_caps eth_renesas_ra_get_capabilities(const struct device *dev,
							     struct net_if *iface __unused)
{
	enum ethernet_hw_caps caps =
		ETHERNET_LINK_10BASE | ETHERNET_LINK_100BASE | ETHERNET_LINK_1000BASE;

	if (IS_ENABLED(CONFIG_NET_PROMISCUOUS_MODE)) {
		caps |= ETHERNET_PROMISC_MODE;
	}

#if defined(CONFIG_ETH_RENESAS_RA_QBV)
	if (((const struct eth_renesas_ra_config *)dev->config)->ptp_clock != NULL) {
		caps |= ETHERNET_QBV;
	}
#else
	ARG_UNUSED(dev);
#endif /* CONFIG_ETH_RENESAS_RA_QBV */

	return caps;
}

static int eth_renesas_ra_set_config(const struct device *dev, struct net_if *iface __unused,
				     enum ethernet_config_type type,
				     const struct ethernet_config *config)
{
	struct eth_renesas_ra_data *data = dev->data;

#if defined(CONFIG_ETH_RENESAS_RA_QBV)
	if ((type == ETHERNET_CONFIG_TYPE_QBV_PARAM) &&
	    (((const struct eth_renesas_ra_config *)dev->config)->ptp_clock != NULL)) {
		int ret;

		(void)k_mutex_lock(&data->link_lock, K_FOREVER);
		ret = eth_renesas_ra_tas_set(&data->tas, &config->qbv_param, data->phy_link_up);
		(void)k_mutex_unlock(&data->link_lock);

		return ret;
	}
#endif /* CONFIG_ETH_RENESAS_RA_QBV */

	if (!IS_ENABLED(CONFIG_NET_PROMISCUOUS_MODE) ||
	    (type != ETHERNET_CONFIG_TYPE_PROMISC_MODE)) {
		return -ENOTSUP;
	}

	(void)k_mutex_lock(&data->link_lock, K_FOREVER);

	data->fsp_cfg.promiscuous =
		config->promisc_mode ? ETHER_PROMISCUOUS_ENABLE : ETHER_PROMISCUOUS_DISABLE;

	if (data->phy_link_up) {
		eth_renesas_ra_rx_filter_set(data);
	}

	(void)k_mutex_unlock(&data->link_lock);

	return 0;
}

#if defined(CONFIG_ETH_RENESAS_RA_QBV)
static int eth_renesas_ra_get_config(const struct device *dev, struct net_if *iface __unused,
				     enum ethernet_config_type type, struct ethernet_config *config)
{
	struct eth_renesas_ra_data *data = dev->data;
	int ret;

	if ((type != ETHERNET_CONFIG_TYPE_QBV_PARAM) ||
	    (((const struct eth_renesas_ra_config *)dev->config)->ptp_clock == NULL)) {
		return -ENOTSUP;
	}

	(void)k_mutex_lock(&data->link_lock, K_FOREVER);
	ret = eth_renesas_ra_tas_get(&data->tas, &config->qbv_param);
	(void)k_mutex_unlock(&data->link_lock);

	return ret;
}
#endif /* CONFIG_ETH_RENESAS_RA_QBV */

#if defined(CONFIG_ETH_RENESAS_RA_PTP)
static const struct device *eth_renesas_ra_get_ptp_dev(const struct device *dev,
							 struct net_if *iface __unused)
{
	const struct eth_renesas_ra_config *config = dev->config;

	return config->ptp_clock;
}

/* The timestamp has only the lower 32 bits of seconds, take the upper bits from now */
static void eth_renesas_ra_ptp_time(const rmac_timestamp_t *ts, const struct net_ptp_time *now,
				    struct net_ptp_time *tm)
{
	uint64_t second = (now->second & ~(uint64_t)UINT32_MAX) | ts->sec_lower;

	if ((second > now->second) && (second > UINT32_MAX)) {
		second -= (uint64_t)UINT32_MAX + 1U;
	}

	tm->second = second;
	tm->nanosecond = ts->ns;
}

static void eth_renesas_ra_timestamp_rx_pkt(const struct device *dev, struct net_pkt *pkt)
{
	const struct eth_renesas_ra_config *config = dev->config;
	struct eth_renesas_ra_data *data = dev->data;
	const rmac_timestamp_t *ts = &data->rx_timestamp;
	struct net_ptp_time now;
	struct net_ptp_time tm;

	/* FSP returns 0 when the descriptor has no valid timestamp */
	if ((config->ptp_clock == NULL) || ((ts->sec_lower == 0U) && (ts->ns == 0U))) {
		return;
	}

	if (ptp_clock_get(config->ptp_clock, &now) != 0) {
		return;
	}

	eth_renesas_ra_ptp_time(ts, &now, &tm);
	net_pkt_set_timestamp(pkt, &tm);
	net_pkt_set_rx_timestamping(pkt, true);
}

/* Passes the TX timestamp of pkt to the network stack */
static void eth_renesas_ra_tx_timestamp_deliver(const struct device *ptp_clock,
						struct net_pkt *pkt, const rmac_timestamp_t *ts)
{
	struct net_ptp_time now;
	struct net_ptp_time tm;

	if (ptp_clock_get(ptp_clock, &now) != 0) {
		return;
	}

	eth_renesas_ra_ptp_time(ts, &now, &tm);
	net_pkt_set_timestamp(pkt, &tm);
	net_if_add_tx_timestamp(pkt);
}

#if defined(CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC)
/*
 * TX timestamps
 *
 * send() registers a frame as pending before writing it. When the frame leaves the port, the
 * TSDI interrupt runs a work item that matches the timestamp by port and TSUN, passes it up and
 * frees the descriptor. A frame past its deadline keeps its slot until send() needs it.
 */

static inline bool eth_ts_is_expired(uint32_t deadline, uint32_t now)
{
	return (int32_t)(now - deadline) >= 0;
}


/*
 * Picks the slot for a new frame. In order of preference:
 * - the entry with the same port and TSUN: TSUN wrapped around, that frame is stale
 * - a free slot
 * - an entry past its deadline
 * Returns NULL when every slot holds a frame within its deadline.
 */
static struct eth_ts_pending *eth_ts_pending_alloc(struct eth_ts_ring *ring, uint8_t port,
						   uint8_t tsun, uint32_t now)
{
	struct eth_ts_pending *free_slot = NULL;
	struct eth_ts_pending *expired = NULL;

	for (size_t i = 0U; i < ETH_TS_PENDING_NUM; i++) {
		struct eth_ts_pending *p = &ring->pending[i];

		if (p->pkt == NULL) {
			if (free_slot == NULL) {
				free_slot = p;
			}
		} else if ((p->port == port) && (p->tsun == tsun)) {
			return p;
		} else if ((expired == NULL) && eth_ts_is_expired(p->deadline, now)) {
			expired = p;
		}
	}

	return (free_slot != NULL) ? free_slot : expired;
}

static void eth_ts_desc_free(layer3_switch_ts_reception_process_descriptor_t *desc)
{
  /* DIE is set again, in case the hardware write-back cleared it */
	desc->ts_reception_descriptor_basic.die = ETH_TS_DESC_DIE_ENABLE;
	desc->ts_reception_descriptor_basic.dt = LAYER3_SWITCH_DESCRIPTOR_TYPE_FEMPTY_ND;
}

/* Find a tx frame waiting for timestamp that match param */
static struct net_pkt *eth_ts_pending_take(struct eth_ts_ring *ring, uint8_t port, uint8_t tsun)
{
	struct net_pkt *pkt = NULL;
	k_spinlock_key_t key;

	key = k_spin_lock(&ring->lock);

	for (size_t i = 0U; i < ETH_TS_PENDING_NUM; i++) {
		struct eth_ts_pending *p = &ring->pending[i];

		if ((p->pkt != NULL) && (p->port == port) && (p->tsun == tsun)) {
			pkt = p->pkt;
			p->pkt = NULL;
			break;
		}
	}

	k_spin_unlock(&ring->lock, key);

	return pkt;
}

static void eth_ts_ring_process(struct k_work *work)
{
	struct eth_ts_ring *ring = CONTAINER_OF(work, struct eth_ts_ring, work);
	layer3_switch_ts_reception_process_descriptor_t *desc = eth_ts_desc_array[ring->timer];

	/* Only this work item reads the descriptors. Skip the last one, it is the LINKFIX. */
	for (size_t i = 0U; i < (ETH_TS_QUEUE_LEN - 1U); i++) {
		struct st_ts_reception_descriptor_result *res =
			&desc[i].ts_reception_descriptor_result;
		rmac_timestamp_t ts = {0};
		struct net_pkt *pkt;
		uint8_t tsun;

		if (res->dt == LAYER3_SWITCH_DESCRIPTOR_TYPE_FEMPTY_ND) {
			continue;
		}

		ts.sec_lower = res->tss;
		ts.ns = res->tsns;
		tsun = res->tsun;
		pkt = eth_ts_pending_take(ring, res->dpn, tsun);
		eth_ts_desc_free(&desc[i]);

		if (pkt != NULL) {
			eth_renesas_ra_tx_timestamp_deliver(ring->ptp_clock, pkt, &ts);
			net_pkt_unref(pkt);
		} else {
			/* Its slot was taken by a newer frame after the deadline */
			LOG_DBG("Dropped late TX timestamp, tsun %u", tsun);
		}
	}
}

static void __maybe_unused eth_ts_isr(const void *arg)
{
	struct eth_ts_ring *ring = &eth_ts_rings[(uintptr_t)arg];

	R_GWCA0->GWTSDIS = BIT(ring->timer);
	R_BSP_IrqStatusClear(ring->irq);

	(void)k_work_submit(&ring->work);
}

static void eth_ts_ring_init(uint8_t timer)
{
	eth_ts_rings[timer].timer = timer;
	k_work_init(&eth_ts_rings[timer].work, eth_ts_ring_process);
}
#endif /* CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC */

/* At init, after R_RMAC_Open() set up the timestamp queue */
static void eth_renesas_ra_tx_timestamp_init(const struct device *dev)
{
#if defined(CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC)
	const struct eth_renesas_ra_config *config = dev->config;

	if (config->ptp_clock == NULL) {
		return;
	}

	eth_ts_rings[config->ptp_timer].ptp_clock = config->ptp_clock;
	R_GWCA0->GWTSDIE |= BIT(config->ptp_timer);
#else
	ARG_UNUSED(dev);
#endif /* CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC */
}

/*
 * Before pkt is written: sets *tx_ts when a TX timestamp is requested for pkt.
 *
 * Asynchronous: registers pkt in the pending table, so that its timestamp cannot arrive first.
 * Returns -ENOBUFS when no slot is free.
 *
 * Otherwise: frees this port's stale timestamps, so that FSP does not match one of them. The
 * queue is shared with the other port on the same gPTP timer.
 */
static int eth_renesas_ra_tx_timestamp_start(const struct device *dev, struct net_pkt *pkt,
					     bool *tx_ts)
{
	const struct eth_renesas_ra_config *config = dev->config;
	struct eth_renesas_ra_data *data = dev->data;

	*tx_ts = false;

	if ((config->ptp_clock == NULL) || !net_pkt_is_tx_timestamping(pkt)) {
		return 0;
	}

#if defined(CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC)
	struct eth_ts_ring *ring = &eth_ts_rings[config->ptp_timer];
	/* FSP puts this TSUN in the descriptor of the next frame, under tx_lock */
	uint8_t tsun = (uint8_t)(data->fsp_ctrl.tx_timestamp_seq_num & ETH_TS_TSUN_MASK);
	uint32_t now = (uint32_t)k_uptime_ticks();
	struct eth_ts_pending *slot;
	struct net_pkt *old_pkt = NULL;
	k_spinlock_key_t key;

	key = k_spin_lock(&ring->lock);

	slot = eth_ts_pending_alloc(ring, data->fsp_cfg.channel, tsun, now);
	if (slot != NULL) {
		old_pkt = slot->pkt;
		slot->pkt = net_pkt_ref(pkt);
		slot->deadline =
			now + k_ms_to_ticks_ceil32(CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_TIMEOUT);
		slot->port = data->fsp_cfg.channel;
		slot->tsun = tsun;
	}

	k_spin_unlock(&ring->lock, key);
  /* This slot is an expired slot, so unref the packet */
	if (old_pkt != NULL) {
		LOG_DBG("No TX timestamp for pkt %p", old_pkt);
		net_pkt_unref(old_pkt);
	}

	if (slot == NULL) {
		LOG_WRN("No free TX timestamp slot");
		return -ENOBUFS;
	}

#else
	const rmac_extended_cfg_t *ext_cfg = data->fsp_cfg.p_extend;
	const layer3_switch_descriptor_queue_cfg_t *queue_cfg = &ext_cfg->p_ts_queue->queue_cfg;

	/* Flush ts descriptor that match our port */
	for (uint32_t i = 0U; i < (queue_cfg->array_length - 1U); i++) {
		struct st_ts_reception_descriptor_result *result =
			&queue_cfg->p_ts_descriptor_array[i].ts_reception_descriptor_result;

		if ((result->dt != LAYER3_SWITCH_DESCRIPTOR_TYPE_FEMPTY_ND) &&
		    (result->dpn == data->fsp_cfg.channel)) {
			LOG_DBG("Drop stale TX timestamp, tsun %u", result->tsun);
			result->dt = LAYER3_SWITCH_DESCRIPTOR_TYPE_FEMPTY_ND;
		}
	}
#endif /* CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC */

	*tx_ts = true;

	return 0;
}

static void eth_renesas_ra_tx_timestamp_cancel(const struct device *dev, struct net_pkt *pkt)
{
#if defined(CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC)
	const struct eth_renesas_ra_config *config = dev->config;
	struct eth_ts_ring *ring = &eth_ts_rings[config->ptp_timer];
	k_spinlock_key_t key;

	key = k_spin_lock(&ring->lock);

	for (size_t i = 0U; i < ETH_TS_PENDING_NUM; i++) {
		if (ring->pending[i].pkt == pkt) {
			net_pkt_unref(pkt);
			ring->pending[i].pkt = NULL;
			break;
		}
	}

	k_spin_unlock(&ring->lock, key);
#else
	/* Nothing was registered */
	ARG_UNUSED(dev);
	ARG_UNUSED(pkt);
#endif /* CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC */
}

/* After the write-back of a frame that requested a TX timestamp */
static void eth_renesas_ra_tx_timestamp_finish(const struct device *dev, struct net_pkt *pkt)
{
#if defined(CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC)
	/* The work item delivers the timestamp */
	ARG_UNUSED(dev);
	ARG_UNUSED(pkt);
#else
	const struct eth_renesas_ra_config *config = dev->config;
	struct eth_renesas_ra_data *data = dev->data;
	rmac_timestamp_t ts = {0};

	/* FSP polled for the timestamp in R_RMAC_Write(), it returns 0 when none was found */
	if ((R_RMAC_GetTxTimestamp(&data->fsp_ctrl, &ts) != FSP_SUCCESS) ||
	    ((ts.sec_lower == 0U) && (ts.ns == 0U))) {
		LOG_DBG("No TX timestamp");
		return;
	}

	eth_renesas_ra_tx_timestamp_deliver(config->ptp_clock, pkt, &ts);
#endif /* CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC */
}

/* When Phy is down, release(unref) all pending tx frame 
 * that is waiting for timestamp 
 */
static void eth_renesas_ra_tx_timestamp_release_port(const struct device *dev)
{
#if defined(CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC)
	const struct eth_renesas_ra_config *config = dev->config;
	struct eth_renesas_ra_data *data = dev->data;
	struct eth_ts_ring *ring;
	k_spinlock_key_t key;

	if (config->ptp_clock == NULL) {
		return;
	}

	ring = &eth_ts_rings[config->ptp_timer];
	key = k_spin_lock(&ring->lock);

	for (size_t i = 0U; i < ETH_TS_PENDING_NUM; i++) {
		struct eth_ts_pending *p = &ring->pending[i];

		if ((p->pkt != NULL) && (p->port == data->fsp_cfg.channel)) {
			net_pkt_unref(p->pkt);
			p->pkt = NULL;
		}
	}

	k_spin_unlock(&ring->lock, key);
#else
	ARG_UNUSED(dev);
#endif /* CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC */
}
#endif /* CONFIG_ETH_RENESAS_RA_PTP */

static bool renesas_ra_eth_rx(const struct device *dev)
{
	struct eth_renesas_ra_data *data = dev->data;
	struct net_pkt *pkt = NULL;
	size_t len = 0;
	fsp_err_t fsp_err = FSP_SUCCESS;
	int ret = 0;
	uint8_t *rx_buf;
	bool rx_buf_held = false;

#if defined(CONFIG_ETH_RENESAS_RA_PTP)
	data->rx_timestamp = (rmac_timestamp_t){0};
	/* This function just saves the pointer, so R_RMAC_Read() can store the timestamp */
	(void)R_RMAC_GetRxTimestamp(&data->fsp_ctrl, &data->rx_timestamp);
#endif /* CONFIG_ETH_RENESAS_RA_PTP */

	fsp_err = R_RMAC_Read(&data->fsp_ctrl, &rx_buf, (uint32_t *)&len);

	if (fsp_err == FSP_SUCCESS) {
		rx_buf_held = true;
	}

	if (fsp_err == FSP_ERR_ETHER_ERROR_NO_DATA) {
		/* Nothing to receive, all desc in queue was read */
		return false;
	} else if (fsp_err != FSP_SUCCESS) {
		LOG_DBG("Failed to read from FIFO");
		ret = -EIO;
		goto rx_end;
	}

	pkt = net_pkt_rx_alloc_with_buffer(data->iface, (size_t)len, NET_AF_UNSPEC, 0,
					   NET_BUF_TIMEOUT);
	if (pkt == NULL) {
		if (rx_buf_held) {
			R_RMAC_RxBufferUpdate(&data->fsp_ctrl, rx_buf);
		}
		LOG_DBG("Failed to obtain RX buffer");
		goto rx_end;
	}

	ret = net_pkt_write(pkt, rx_buf, len);
	if (ret < 0) {
		if (rx_buf_held) {
			R_RMAC_RxBufferUpdate(&data->fsp_ctrl, rx_buf);
		}
		LOG_DBG("Failed to append RX buffer to packet");
		net_pkt_unref(pkt);
		goto rx_end;
	}

	fsp_err = R_RMAC_RxBufferUpdate(&data->fsp_ctrl, (void *)rx_buf);
	if (fsp_err != FSP_SUCCESS) {
		LOG_DBG("Failed to release RX buffer");
	}

#if defined(CONFIG_ETH_RENESAS_RA_PTP)
	eth_renesas_ra_timestamp_rx_pkt(dev, pkt);
#endif /* CONFIG_ETH_RENESAS_RA_PTP */

	ret = net_recv_data(net_pkt_iface(pkt), pkt);
	if (ret < 0) {
		LOG_DBG("Failed to push pkt to network stack");
		net_pkt_unref(pkt);
	}

rx_end:
	if (ret < 0) {
		eth_stats_update_errors_rx(data->iface);
	}

	return true;
}

static void eth_rx_thread(void *arg1, void *unused1, void *unused2)
{
	const struct device *dev = (const struct device *)arg1;
	struct eth_renesas_ra_data *data = dev->data;

	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);

	while (1) {
		k_sem_take(&data->rx_sem, K_FOREVER);
		while (renesas_ra_eth_rx(dev)) {
		}
	}
}

static void eth_renesas_ra_init_iface(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	struct eth_renesas_ra_data *data = dev->data;
	const struct eth_renesas_ra_config *config = dev->config;

	net_if_set_link_addr(iface, data->mac_addr, sizeof(data->mac_addr), NET_LINK_ETHERNET);

	if (data->iface == NULL) {
		data->iface = iface;
	}

	if (!device_is_ready(config->phy_dev)) {
		LOG_DBG("Phy is not ready");
		return;
	}

	ethernet_init(iface);

	net_if_carrier_off(data->iface);

	phy_link_callback_set(config->phy_dev, &phy_link_cb, (void *)dev);

	k_thread_create(&data->rx_thread, data->rx_thread_stack,
			K_KERNEL_STACK_SIZEOF(data->rx_thread_stack), eth_rx_thread, (void *)dev,
			NULL, NULL, K_PRIO_COOP(CONFIG_ETH_RENESAS_RA_RX_THREAD_PRIORITY), 0,
			K_NO_WAIT);

	k_thread_name_set(&data->rx_thread, "eth_renesas_ra_rx");
}

#if defined(CONFIG_NET_STATISTICS_ETHERNET)
static struct net_stats_eth *eth_renesas_ra_get_stats(const struct device *dev,
						      struct net_if *iface __unused)
{
	struct eth_renesas_ra_data *data = dev->data;

	return &data->stats;
}

#endif /* CONFIG_NET_STATISTICS_ETHERNET */

const struct device *eth_renesas_ra_get_phy(const struct device *dev, struct net_if *iface __unused)
{
	const struct eth_renesas_ra_config *config = dev->config;

	return config->phy_dev;
}

static int eth_renesas_ra_tx(const struct device *dev, struct net_pkt *pkt)
{
	struct eth_renesas_ra_data *data = dev->data;
	size_t len = net_pkt_get_len(pkt);
	fsp_err_t fsp_err = FSP_ERR_NOT_INITIALIZED;
	int ret = 0;
	uint8_t *tx_buf;
	rmac_write_cfg_t write_cfg = {
		/* Traffic class uses ETHA queue and TAS gate */
		.ipv = (uint32_t)net_tx_priority2tc(net_pkt_priority(pkt)),
	};
#if defined(CONFIG_ETH_RENESAS_RA_PTP)
	bool tx_ts = false;
#endif /* CONFIG_ETH_RENESAS_RA_PTP */

	(void)k_mutex_lock(&data->tx_lock, K_FOREVER);

	tx_buf = data->tx_buf_header[data->tx_buf_idx].buf;
	data->tx_buf_idx = (data->tx_buf_idx + 1) % (data->tx_buf_num);

#if defined(CONFIG_ETH_RENESAS_RA_USE_HW_WRITEBACK)
	k_sem_reset(&data->tx_sem);
#endif

	ret = net_pkt_read(pkt, tx_buf, len);
	if (ret < 0) {
		LOG_DBG("Failed to read TX packet");
		goto tx_end;
	}

	if (len > NET_ETH_MAX_FRAME_SIZE) {
		ret = -EINVAL;
		LOG_DBG("TX packet too large");
		goto tx_end;
	}

#if defined(CONFIG_ETH_RENESAS_RA_PTP)
	ret = eth_renesas_ra_tx_timestamp_start(dev, pkt, &tx_ts);
	if (ret != 0) {
		goto tx_end;
	}

	write_cfg.tx_timestamp_enable = tx_ts ? 1U : 0U;
#endif /* CONFIG_ETH_RENESAS_RA_PTP */

	fsp_err = R_RMAC_SetWriteConfig(&data->fsp_ctrl, &write_cfg);
	if (fsp_err == FSP_SUCCESS) {
		fsp_err = R_RMAC_Write(&data->fsp_ctrl, tx_buf, (uint32_t)len);
	}

	if (fsp_err != FSP_SUCCESS) {
		ret = (fsp_err == FSP_ERR_ETHER_ERROR_TRANSMIT_BUFFER_FULL) ? -ENOBUFS : -EIO;
		LOG_DBG("Write to FIFO failed, err=%d", fsp_err);
#if defined(CONFIG_ETH_RENESAS_RA_PTP)
		if (tx_ts) {
			eth_renesas_ra_tx_timestamp_cancel(dev, pkt);
		}
#endif /* CONFIG_ETH_RENESAS_RA_PTP */
	}

tx_end:

#if defined(CONFIG_ETH_RENESAS_RA_USE_HW_WRITEBACK)
	if (fsp_err == FSP_SUCCESS) {
		/* wait descriptor write back complete */
		ret = k_sem_take(&data->tx_sem, RMAC_TX_TIMEOUT);

		uint8_t *sent_buf = NULL;

		fsp_err = R_RMAC_TxStatusGet(&data->fsp_ctrl, &sent_buf);
		if (fsp_err != FSP_SUCCESS || sent_buf != tx_buf) {
			ret = -EIO;
		}
	}
#endif

#if defined(CONFIG_ETH_RENESAS_RA_PTP)
	if (tx_ts && (ret == 0)) {
		eth_renesas_ra_tx_timestamp_finish(dev, pkt);
	}
#endif /* CONFIG_ETH_RENESAS_RA_PTP */

	(void)k_mutex_unlock(&data->tx_lock);

	return ret;
}

static int renesas_ra_eswm_init(const struct device *dev)
{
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

		/* Internal phy clock should be 25/50 MHz */
		if (phy_ref_rate != ETHPHYCLK_25MHZ && phy_ref_rate != ETHPHYCLK_50MHZ) {
			LOG_DBG("Internal PHY clock %d differ from 25/50 MHz", phy_ref_rate);
		}
	}

	/* Clock restrictions for eswm on HM */
	if ((gwcaclk * 1.5 < eswclk) || (eswclk <= pclk) || (gwcaclk <= pclk)) {
		LOG_ERR("ESWM clock invalid");
		return -EIO;
	}

#if defined(CONFIG_ETH_RENESAS_RA_QBV)
	eth_renesas_ra_tas_clk_set_rate(eswclk);
#endif /* CONFIG_ETH_RENESAS_RA_QBV */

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

#if defined(CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC)
	for (uint8_t t = 0U; t < BSP_FEATURE_ESWM_GPTP_TIMER_NUM; t++) {
		eth_ts_ring_init(t);
	}
#endif /* CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC */

	config->en_irq();

	return 0;
}

static int renesas_ra_eth_init(const struct device *dev)
{
	struct eth_renesas_ra_data *data = dev->data;
	const struct eth_renesas_ra_config *config = dev->config;
	fsp_err_t fsp_err = FSP_SUCCESS;
	int ret = 0;

	ret = pinctrl_apply_state(config->pin_cfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		return ret;
	}

	(void)net_eth_mac_load(&config->mcfg, data->mac_addr);

	data->fsp_cfg.p_mac_address = data->mac_addr;

	if (data->fsp_ctrl.open != 0) {
		R_RMAC_Close(&data->fsp_ctrl);
	}

	fsp_err = R_RMAC_Open(&data->fsp_ctrl, &data->fsp_cfg);
	if (fsp_err != FSP_SUCCESS) {
		LOG_ERR("RMAC open failed, err=%d", fsp_err);
		return -EIO;
	}

	phy_type_setting(dev);

	fsp_err = R_RMAC_CallbackSet(&data->fsp_ctrl, (void *)&eth_rmac_cb, (void *)dev,
				     &data->fsp_cb);
	if (fsp_err != FSP_SUCCESS) {
		LOG_ERR("RMAC set cb failed, err=%d", fsp_err);
		return -EIO;
	}

	k_sem_init(&data->rx_sem, 0, K_SEM_MAX_LIMIT);
	k_mutex_init(&data->tx_lock);
	k_mutex_init(&data->link_lock);
#if defined(CONFIG_ETH_RENESAS_RA_PTP)
	eth_renesas_ra_tx_timestamp_init(dev);
#endif /* CONFIG_ETH_RENESAS_RA_PTP */
#if defined(CONFIG_ETH_RENESAS_RA_QBV)
	eth_renesas_ra_tas_init(
		&data->tas,
		((const rmac_extended_cfg_t *)data->fsp_cfg.p_extend)->p_ether_switch->p_ctrl,
		data->fsp_cfg.channel, config->ptp_clock, config->ptp_timer);
#endif /* CONFIG_ETH_RENESAS_RA_QBV */
#if defined(CONFIG_ETH_RENESAS_RA_USE_HW_WRITEBACK)
	k_sem_init(&data->tx_sem, 0, 1);
#endif

	return 0;
}

static DEVICE_API(ethernet, eth_renesas_ra_api) = {
	.iface_api.init = eth_renesas_ra_init_iface,
#if defined(CONFIG_NET_STATISTICS_ETHERNET)
	.get_stats = eth_renesas_ra_get_stats,
#endif /* CONFIG_NET_STATISTICS_ETHERNET */
	.get_capabilities = eth_renesas_ra_get_capabilities,
	.set_config = eth_renesas_ra_set_config,
#if defined(CONFIG_ETH_RENESAS_RA_QBV)
	.get_config = eth_renesas_ra_get_config,
#endif /* CONFIG_ETH_RENESAS_RA_QBV */
	.get_phy = eth_renesas_ra_get_phy,
	.send = eth_renesas_ra_tx,
#if defined(CONFIG_ETH_RENESAS_RA_PTP)
	.get_ptp_clock = eth_renesas_ra_get_ptp_dev,
#endif /* CONFIG_ETH_RENESAS_RA_PTP */
};

#define DT_DRV_COMPAT renesas_ra_eswm

#define ETH_USE_INTERNAL_PHY_CLK(id)                                                               \
	UTIL_AND(DT_NODE_HAS_COMPAT(id, renesas_ra_ethernet_rmac),                                 \
		 DT_ENUM_HAS_VALUE(id, phy_clock_type, internal))

/* gPTP timer number from the ptp-clock property, 0 if there is none */
#define ETH_PTP_TIMER_OF_CLOCK(clock_id)                                                           \
	COND_CODE_1(DT_NODE_HAS_COMPAT(clock_id, renesas_ra_gptp_timer), (DT_REG_ADDR(clock_id)),  \
		    (0))
#define ETH_NODE_PTP_TIMER(id)                                                                     \
	COND_CODE_1(DT_NODE_HAS_PROP(id, ptp_clock),                                               \
		    (ETH_PTP_TIMER_OF_CLOCK(DT_PHANDLE(id, ptp_clock))), (0))

#define ETH_GPTP_TIMER_NUMBER_ENTRY(id)                                                            \
	IF_ENABLED(DT_NODE_HAS_COMPAT(id, renesas_ra_ethernet_rmac),                               \
		   ([DT_PROP(id, channel)] = ETH_NODE_PTP_TIMER(id),))

PINCTRL_DT_INST_DEFINE(0);

#if defined(CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC)
/* Timestamp data interrupt of gPTP timer t, needed when a port uses that timer */
#define ETH_TS_IRQ_INIT(t)                                                                         \
	IF_ENABLED(DT_INST_IRQ_HAS_NAME(0, tsdi##t),                                               \
		   (R_ICU->IELSR_b[DT_INST_IRQ_BY_NAME(0, tsdi##t, irq)].IELS =                    \
			    BSP_PRV_IELS_ENUM(EVENT_ETHER_TSDI##t);                                \
		    eth_ts_rings[t].irq = DT_INST_IRQ_BY_NAME(0, tsdi##t, irq);                    \
		    IRQ_CONNECT(DT_INST_IRQ_BY_NAME(0, tsdi##t, irq),                              \
				DT_INST_IRQ_BY_NAME(0, tsdi##t, priority), eth_ts_isr,             \
				(const void *)(uintptr_t)t, 0);                                    \
		    irq_enable(DT_INST_IRQ_BY_NAME(0, tsdi##t, irq));))
#endif /* CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC */

static void renesas_ra_eswm_init_irq(void)
{
#if defined(CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC)
	ETH_TS_IRQ_INIT(0)
	ETH_TS_IRQ_INIT(1)
#endif /* CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC */

	R_ICU->IELSR_b[DT_INST_IRQ_BY_NAME(0, gwdi, irq)].IELS =
		BSP_PRV_IELS_ENUM(EVENT_ETHER_GWDI0);
	IRQ_CONNECT(DT_INST_IRQ_BY_NAME(0, gwdi, irq), DT_INST_IRQ_BY_NAME(0, gwdi, priority),
		    layer3_switch_gwdi_isr, DEVICE_DT_INST_GET(0), 0);
	irq_enable(DT_INST_IRQ_BY_NAME(0, gwdi, irq));
}

static layer3_switch_extended_cfg_t eswm_ext_cfg = {
	.p_ether_phy_instances = {NULL, NULL},
	.fowarding_target_port_masks = {LAYER3_SWITCH_PORT_BITMASK_PORT2,
					LAYER3_SWITCH_PORT_BITMASK_PORT2},
	.gptp_timer_numbers = {DT_INST_FOREACH_CHILD_STATUS_OKAY(0, ETH_GPTP_TIMER_NUMBER_ENTRY)},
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
static ether_switch_instance_t eswm_inst = {
	.p_ctrl = (ether_switch_ctrl_t *)&eswm_ctrl,
	.p_cfg = (ether_switch_cfg_t *)&eswm_cfg,
	.p_api = (ether_switch_api_t *)&g_ether_switch_on_layer3_switch,
};
static struct eswm_renesas_ra_data eswm_data = {
	.fsp_ctrl = &eswm_ctrl,
	.fsp_cfg = &eswm_cfg,
};
static struct eswm_renesas_ra_config eswm_config = {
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
	.en_irq = &renesas_ra_eswm_init_irq,
};
DEVICE_DT_INST_DEFINE(0, renesas_ra_eswm_init, NULL, &eswm_data, &eswm_config, POST_KERNEL,
		      CONFIG_ETH_INIT_PRIORITY, NULL);

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT renesas_ra_ethernet_rmac

#define ETH_TX_QUEUE_NUM(n) DT_INST_PROP(n, txq_num)
#define ETH_RX_QUEUE_NUM(n) DT_INST_PROP(n, rxq_num)
#define ETH_TX_QUEUE_LEN(n) DT_INST_PROP(n, txq_len)
#define ETH_RX_QUEUE_LEN(n) DT_INST_PROP(n, rxq_len)
#define ETH_TX_BUF_NUM(n)   DT_INST_PROP(n, txb_num)
#define ETH_RX_BUF_NUM(n)   DT_INST_PROP(n, rxb_num)
#define ETH_BUF_NUM(n)      (ETH_TX_BUF_NUM(n) + ETH_RX_BUF_NUM(n))
#define ETH_DESC_NUM(n)                                                                            \
	(ETH_TX_QUEUE_NUM(n) * (ETH_TX_QUEUE_LEN(n) - 1) +                                         \
	 (ETH_RX_QUEUE_NUM(n) * (ETH_RX_QUEUE_LEN(n) - 1)))

#define ETH_PTP_CLOCK_NODE(n) DT_INST_PHANDLE(n, ptp_clock)

#define ETH_PTP_CLOCK_DEV(n)                                                                       \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(n, ptp_clock),                                           \
		    (DEVICE_DT_GET_OR_NULL(ETH_PTP_CLOCK_NODE(n))), (NULL))

/* ptp-clock must point to a gPTP timer of the parent ESWM */
#define ETH_PTP_CLOCK_CHECK_ESWM(n)                                                                \
	BUILD_ASSERT(DT_SAME_NODE(DT_PARENT(DT_PARENT(ETH_PTP_CLOCK_NODE(n))), DT_INST_PARENT(n)), \
		     "ptp-clock must be a gPTP timer of the same ESWM");

#define ETH_PTP_CLOCK_CHECK_COMPAT(n)                                                              \
	COND_CODE_1(DT_NODE_HAS_COMPAT(ETH_PTP_CLOCK_NODE(n), renesas_ra_gptp_timer),              \
		    (ETH_PTP_CLOCK_CHECK_ESWM(n)),                                                 \
		    (BUILD_ASSERT(0, "ptp-clock must point to a renesas,ra-gptp-timer node");))

#define ETH_PTP_CLOCK_CHECK(n)                                                                     \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(n, ptp_clock), (ETH_PTP_CLOCK_CHECK_COMPAT(n)), ())

#define ETH_PHY_CLOCK_TYPE(n)                                                                      \
	DT_INST_ENUM_HAS_VALUE(n, phy_clock_type, xtal) ? ETH_PHY_REF_CLK_XTAL                     \
							: ETH_PHY_REF_CLK_INTERNAL

/* Buffers declare */
#define ETH_TX_BUF_DECLARE(idx, n)                                                                 \
	static uint8_t eth##n##_tx_buf##idx[ETH_BUF_SIZE] __eth_renesas_buf;
#define ETH_RX_BUF_DECLARE(idx, n)                                                                 \
	static uint8_t eth##n##_rx_buf##idx[ETH_BUF_SIZE] __eth_renesas_buf;
#define ETH_TX_BUF_PTR_DECLARE(idx, n) (uint8_t *)&eth##n##_tx_buf##idx[0]
#define ETH_RX_BUF_PTR_DECLARE(idx, n) (uint8_t *)&eth##n##_rx_buf##idx[0]

/* Descriptors declare */
#define ETH_TX_DESC_DECLARE(idx, n)                                                                \
	static layer3_switch_descriptor_t                                                          \
		eth##n##_tx_desc_array##idx[ETH_TX_BUF_NUM(n)] __eth_renesas_desc;
#define ETH_RX_DESC_DECLARE(idx, n)                                                                \
	static layer3_switch_descriptor_t                                                          \
		eth##n##_rx_desc_array##idx[ETH_RX_BUF_NUM(n)] __eth_renesas_desc;

/* GWCA descriptor parts, see the GWDCCi.EDE and GWDCCi.ETS descriptor formats */
#define ETH_DESC_BASIC_SIZE 8U /* DIE, DT, DS, INFO0, PTR */
#define ETH_DESC_EXT_SIZE   8U /* INFO1, GWDCCi.EDE = 1 */
#define ETH_DESC_TS_SIZE    8U /* TSNS, TSS, GWDCCi.ETS = 1 */

/* LAYER3_SWITCH_CFG_GPTP_ENABLE makes descriptors 24 bytes, which needs GWDCCi.ETS on all queues */
#if defined(CONFIG_ETH_RENESAS_RA_PTP)
#define ETH_TIMESTAMP_STORAGE LAYER3_SWITCH_RX_TIMESTAMP_STORAGE_ENABLE
#define ETH_DESC_SIZE         (ETH_DESC_BASIC_SIZE + ETH_DESC_EXT_SIZE + ETH_DESC_TS_SIZE)
#else
#define ETH_TIMESTAMP_STORAGE LAYER3_SWITCH_RX_TIMESTAMP_STORAGE_DISABLE
#define ETH_DESC_SIZE         (ETH_DESC_BASIC_SIZE + ETH_DESC_EXT_SIZE)
#endif /* CONFIG_ETH_RENESAS_RA_PTP */

BUILD_ASSERT(sizeof(layer3_switch_descriptor_t) == ETH_DESC_SIZE,
	     "descriptor size does not match the GWDCCi.ETS setting");

/* Asynchronous TX timestamps need the TSDI interrupt of the port's gPTP timer */
#define ETH_TS_IRQ_CHECK(n)                                                                        \
	BUILD_ASSERT(!IS_ENABLED(CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC) ||                  \
			     !DT_INST_NODE_HAS_PROP(n, ptp_clock) ||                               \
			     ((ETH_NODE_PTP_TIMER(DT_DRV_INST(n)) == 0)                            \
				      ? DT_IRQ_HAS_NAME(DT_INST_PARENT(n), tsdi0)                  \
				      : DT_IRQ_HAS_NAME(DT_INST_PARENT(n), tsdi1)),                \
		     "CONFIG_ETH_RENESAS_RA_PTP_TX_TIMESTAMP_ASYNC needs the tsdi0 or tsdi1 "      \
		     "interrupt of the port's gPTP timer in the ESWM node");

/* For a TX timestamp queue, FSP ignores type and p_descriptor_array */
#define ETH_TS_QUEUE_DECLARE(n)                                                                    \
	BUILD_ASSERT(ETH_NODE_PTP_TIMER(DT_DRV_INST(n)) < BSP_FEATURE_ESWM_GPTP_TIMER_NUM,         \
		     "ptp-clock is not a gPTP timer of this device");                              \
	ETH_TS_IRQ_CHECK(n)                                                                        \
	static rmac_queue_info_t eth##n##_ts_queue = {                                             \
		.queue_cfg =                                                                       \
			{                                                                          \
				.array_length = ETH_TS_QUEUE_LEN,                                  \
				.p_descriptor_array = NULL,                                        \
				.p_ts_descriptor_array =                                           \
					eth_ts_desc_array[ETH_NODE_PTP_TIMER(DT_DRV_INST(n))],     \
				.ports = BIT(DT_INST_PROP(n, channel)),                            \
				.type = LAYER3_SWITCH_QUEUE_TYPE_RX,                               \
				.descriptor_format =                                               \
					LAYER3_SWITCH_DISCRIPTOR_FORMTAT_TX_TIMESTAMP,             \
			},                                                                         \
	};

/* Queues declare */
#define ETH_TX_QUEUE_DECLARE(idx, n)                                                               \
	{                                                                                          \
		.queue_cfg =                                                                       \
			{                                                                          \
				.array_length = ETH_TX_QUEUE_LEN(n),                               \
				.p_descriptor_array = eth##n##_tx_desc_array##idx,                 \
				.p_ts_descriptor_array = NULL,                                     \
				.ports = BIT(DT_INST_PROP(n, channel)),                            \
				.type = LAYER3_SWITCH_QUEUE_TYPE_TX,                               \
				.write_back_mode = LAYER3_SWITCH_WRITE_BACK_MODE_FULL,             \
				.descriptor_format = LAYER3_SWITCH_DISCRIPTOR_FORMTAT_EXTENDED,    \
				.rx_timestamp_storage = ETH_TIMESTAMP_STORAGE,                     \
			},                                                                         \
	}
#define ETH_RX_QUEUE_DECLARE(idx, n)                                                               \
	{                                                                                          \
		.queue_cfg =                                                                       \
			{                                                                          \
				.array_length = ETH_RX_QUEUE_LEN(n),                               \
				.p_descriptor_array = eth##n##_rx_desc_array##idx,                 \
				.p_ts_descriptor_array = NULL,                                     \
				.ports = BIT(DT_INST_PROP(n, channel)),                            \
				.type = LAYER3_SWITCH_QUEUE_TYPE_RX,                               \
				.write_back_mode = LAYER3_SWITCH_WRITE_BACK_MODE_FULL,             \
				.descriptor_format = LAYER3_SWITCH_DISCRIPTOR_FORMTAT_EXTENDED,    \
				.rx_timestamp_storage = ETH_TIMESTAMP_STORAGE,                     \
			},                                                                         \
	}

/* Buffer configuration for device data */
#define ETH_RENESAS_RA_DATA_BUF_MODE ETHER_ZEROCOPY_ENABLE
#define ETH_TX_BUF_HEADER_DECLARE(idx, n)                                                          \
	{                                                                                          \
		.buf = ETH_TX_BUF_PTR_DECLARE(idx, n),                                             \
	}
#define ETH_RENESAS_RA_DATA_BUF_DECLARE(n)                                                         \
	struct eth_renesas_ra_buf_header eth##n##_tx_buf_header[] = {                              \
		LISTIFY(ETH_TX_BUF_NUM(n), ETH_TX_BUF_HEADER_DECLARE, (,), n),                     \
	}
#define ETH_RENESAS_RA_DATA_BUF_PROP_DECLARE(n)                                                    \
	.tx_buf_header = eth##n##_tx_buf_header, .tx_buf_idx = 0, .tx_buf_num = ETH_TX_BUF_NUM(n)

#define ETH_RENESAS_RA_INIT(n)                                                                     \
	BUILD_ASSERT(DT_INST_PROP(n, channel) <= BSP_FEATURE_ETHER_NUM_CHANNELS);                  \
	BUILD_ASSERT(                                                                              \
		(ETH_TX_QUEUE_NUM(n) + ETH_RX_QUEUE_NUM(n) <=                                      \
		 LAYER3_SWITCH_CFG_AVAILABLE_QUEUE_NUM) &&                                         \
			(LAYER3_SWITCH_CFG_AVAILABLE_QUEUE_NUM < BSP_FEATURE_ESWM_MAX_QUEUE_NUM),  \
		"invalid queue settings");                                                         \
	BUILD_ASSERT(ETH_DESC_NUM(n) <= ETH_BUF_NUM(n), "invalid buffer settings");                \
	ETH_PTP_CLOCK_CHECK(n)                                                                     \
                                                                                                   \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
	LISTIFY(ETH_RX_BUF_NUM(n), ETH_RX_BUF_DECLARE, (), n);                                     \
	LISTIFY(ETH_TX_BUF_NUM(n), ETH_TX_BUF_DECLARE, (), n);                                     \
	static uint8_t *eth##n##_pp_buffers[] = {                                                  \
		LISTIFY(ETH_RX_BUF_NUM(n), ETH_RX_BUF_PTR_DECLARE, (,), n),                        \
				       LISTIFY(ETH_TX_BUF_NUM(n), ETH_TX_BUF_PTR_DECLARE, (,), n), \
	};                                                                                         \
                                                                                                   \
	LISTIFY(ETH_RX_QUEUE_NUM(n), ETH_RX_DESC_DECLARE, (), n);                                  \
	LISTIFY(ETH_TX_QUEUE_NUM(n), ETH_TX_DESC_DECLARE, (), n);                                  \
	static rmac_queue_info_t eth##n##_rx_queue_list[ETH_RX_QUEUE_NUM(n)] = {                   \
		LISTIFY(ETH_RX_QUEUE_NUM(n), ETH_RX_QUEUE_DECLARE, (,), n),                        \
	};                                                                                         \
	static rmac_queue_info_t eth##n##_tx_queue_list[ETH_TX_QUEUE_NUM(n)] = {                   \
		LISTIFY(ETH_TX_QUEUE_NUM(n), ETH_TX_QUEUE_DECLARE, (,), n),                        \
	};                                                                                         \
	static rmac_buffer_node_t eth##n##_buffer_node_list[ETH_BUF_NUM(n)];                       \
	ETH_RENESAS_RA_DATA_BUF_DECLARE(n);                                                        \
	IF_ENABLED(CONFIG_ETH_RENESAS_RA_PTP, (ETH_TS_QUEUE_DECLARE(n)))                           \
                                                                                                   \
	static rmac_extended_cfg_t eth##n##_ext_cfg = {                                            \
		.p_ether_switch = &eswm_inst,                                                      \
		IF_ENABLED(CONFIG_ETH_RENESAS_RA_PTP, (.p_ts_queue = &eth##n##_ts_queue,))         \
		.tx_queue_num = ETH_TX_QUEUE_NUM(n),                                               \
		.rx_queue_num = ETH_RX_QUEUE_NUM(n),                                               \
		.p_tx_queue_list = eth##n##_tx_queue_list,                                         \
		.p_rx_queue_list = eth##n##_rx_queue_list,                                         \
		.p_buffer_node_list = eth##n##_buffer_node_list,                                   \
		.buffer_node_num = ETH_BUF_NUM(n),                                                 \
		.rmpi_irq = FSP_INVALID_VECTOR,                                                    \
		.rmpi_ipl = BSP_IRQ_DISABLED,                                                      \
	};                                                                                         \
	static struct eth_renesas_ra_data eth##n##_renesas_ra_data = {                             \
		.fsp_cfg =                                                                         \
			{                                                                          \
				.channel = DT_INST_PROP(n, channel),                               \
				.num_tx_descriptors = ETH_TX_BUF_NUM(n),                           \
				.num_rx_descriptors = ETH_RX_BUF_NUM(n),                           \
				.pp_ether_buffers = eth##n##_pp_buffers,                           \
				.ether_buffer_size = ETH_BUF_SIZE,                                 \
				.padding = ETHER_PADDING_DISABLE,                                  \
				.zerocopy = ETH_RENESAS_RA_DATA_BUF_MODE,                          \
				.multicast = ETHER_MULTICAST_ENABLE,                               \
				.promiscuous = ETHER_PROMISCUOUS_DISABLE,                          \
				.flow_control = ETHER_FLOW_CONTROL_DISABLE,                        \
				.p_callback = &eth_rmac_cb,                                        \
				.p_context = (void *)DEVICE_DT_INST_GET(n),                        \
				.p_extend = &eth##n##_ext_cfg,                                     \
			},                                                                         \
		ETH_RENESAS_RA_DATA_BUF_PROP_DECLARE(n)};                                          \
	static struct eth_renesas_ra_config eth##n##_renesas_ra_config = {                         \
		.mcfg = NET_ETH_MAC_DT_INST_CONFIG_INIT(n),                                        \
		.phy_conn_type = DT_INST_ENUM_IDX(n, phy_connection_type),                         \
		.pin_cfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                      \
		.phy_dev = DEVICE_DT_GET(DT_INST_PHANDLE(n, phy_handle)),                          \
		IF_ENABLED(CONFIG_ETH_RENESAS_RA_PTP,                                              \
			   (.ptp_clock = ETH_PTP_CLOCK_DEV(n),                                     \
			    .ptp_timer = ETH_NODE_PTP_TIMER(DT_DRV_INST(n)),))                     \
	};                                                                                         \
	ETH_NET_DEVICE_DT_INST_DEFINE(n, renesas_ra_eth_init, NULL, &eth##n##_renesas_ra_data,     \
				      &eth##n##_renesas_ra_config, CONFIG_ETH_INIT_PRIORITY,       \
				      &eth_renesas_ra_api, NET_ETH_MTU);

DT_INST_FOREACH_STATUS_OKAY(ETH_RENESAS_RA_INIT);
