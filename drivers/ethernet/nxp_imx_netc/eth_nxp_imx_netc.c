/*
 * SPDX-FileCopyrightText: Copyright 2024-2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_LEVEL CONFIG_ETHERNET_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(nxp_imx_eth);

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/mbox.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/phy.h>
#include <ethernet/eth_stats.h>
#include <zephyr/net/dsa_core.h>
#ifdef CONFIG_GIC_V3_ITS
#include <zephyr/drivers/interrupt_controller/gicv3_its.h>
#endif
#include "../eth.h"
#include "eth_nxp_imx_netc_priv.h"

#ifdef CONFIG_ETH_NXP_IMX_MSGINTR
/* Devices sharing the MSGINTR line; msgintr_isr dispatches Tx/Rx across them. */
const struct device *netc_dev_list[NETC_DRV_MAX_INST_SUPPORT];
#endif

#ifdef CONFIG_PTP_CLOCK_NXP_NETC
static void netc_eth_pkt_get_timestamp(struct net_pkt *pkt, const struct device *ptp_clock,
				       uint32_t timestamp)
{
	struct net_ptp_time ptp_time = {0};
	uint64_t time_ns;
	uint32_t time_h;
	uint32_t time_l;

	/*
	 * Packet timestamp is lower 32-bit ns value.
	 * Need to reconstruct 64-bit ns value with ptp clock time.
	 */
	ptp_clock_get(ptp_clock, &ptp_time);

	time_ns = ptp_time.second * NSEC_PER_SEC + ptp_time.nanosecond;
	time_h = time_ns >> 32;
	time_l = time_ns & 0xffffffff;

	/* Check if wrap happened. */
	if (time_l <= timestamp) {
		time_h--;
	}

	time_ns = (uint64_t)time_h << 32 | timestamp;

	pkt->timestamp.nanosecond = time_ns % NSEC_PER_SEC;
	pkt->timestamp.second = time_ns / NSEC_PER_SEC;
}

const struct device *netc_eth_get_ptp_clock(const struct device *dev, struct net_if *iface __unused)
{
	DEVICE_DT_ASSUME_ANY(dev, nxp_imx_netc_psi, nxp_imx_netc_vsi);

	const struct netc_eth_config *cfg = dev->config;

	return cfg->ptp_clock;
}
#endif

#if defined(NETC_SWITCH_NO_TAG_DRIVER_SUPPORT) && defined(CONFIG_PTP_CLOCK_NXP_NETC)
static status_t netc_eth_get_tx_response(const struct device *dev, swt_tsr_resp_t *tsr)
{
	struct netc_eth_data *data = dev->data;
	netc_rx_bdr_t *rx_bdr = &data->handle.rxBdRing[0];
	netc_rx_bd_t *rx_bd = &rx_bdr->bdBase[rx_bdr->index];
	uint64_t rx_dma_addr;
	uint16_t index;
	status_t result = kStatus_Fail;

	/*
	 * Check the current buffer descriptor's ready flag.
	 * The flag in first BD indicates entire frame ready status.
	 */
	if ((rx_bd->resp.isReady != 0) &&
	    ((netc_host_reason_t)rx_bd->resp.hr == kNETC_TimestampResp) &&
	    (rx_bd->resp.error == 0)) {
		tsr->timestamp = rx_bd->resp.timestamp;
		tsr->txtsid = rx_bd->resp.txtsid;

		/* Set the Rx buffer address in BD which is overwritten by BD writeback. */
		index = rx_bdr->extendDesc ? (rx_bdr->index / 2) : rx_bdr->index;
		rx_dma_addr = rx_bdr->buffArray[index];
#if defined(FSL_FEATURE_MEMORY_HAS_ADDRESS_OFFSET) && FSL_FEATURE_MEMORY_HAS_ADDRESS_OFFSET
		rx_dma_addr = (uint64_t)MEMORY_ConvertMemoryMapAddress((uintptr_t)rx_dma_addr,
			kMEMORY_Local2DMA);
#endif
		rx_bd->standard.addr = rx_dma_addr;

		/* Updates the receive buffer descriptors flags, only clear necessary field. */
		rx_bd->writeback.isFinal = 0;
		rx_bd->writeback.isReady = 0;
		if (rx_bdr->extendDesc) {
			/* Extended BD occupies one more 16 bytes space. */
			rx_bdr->index = EP_IncreaseIndex(rx_bdr->index, rx_bdr->len);
		}

		rx_bdr->index = EP_IncreaseIndex(rx_bdr->index, rx_bdr->len);

		/* Update the Rx consumer index to free BD. */
		index = rx_bdr->extendDesc ? (rx_bdr->index / 2U) : rx_bdr->index;
		NETC_SISetRxConsumer(data->handle.hw.si, 0, index);
		result = kStatus_Success;
	}

	return result;
}
#endif

int netc_eth_rx(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, nxp_imx_netc_psi, nxp_imx_netc_vsi);

#ifdef CONFIG_DT_HAS_NXP_IMX_NETC_VSI_ENABLED
	const struct netc_eth_config *cfg = dev->config;
#endif
	struct netc_eth_data *data = dev->data;
	struct net_if *iface_dst = data->iface;
#if defined(NETC_SWITCH_NO_TAG_DRIVER_SUPPORT)
	struct ethernet_context *ctx = net_if_l2_data(iface_dst);
	struct dsa_switch_context *dsa_switch_ctx = ctx->dsa_switch_ctx;
#endif
	netc_frame_attr_t attr = {0};
	uint8_t *rx_frame = data->rx_frame;
	struct net_pkt *pkt;
	int ret = 0;
	status_t result;
	status_t rx_result;
	uint32_t length;

	/* Check rx frame */
	rx_result = EP_GetRxFrameSize(&data->handle, 0, &length);
	if (rx_result == kStatus_NETC_RxFrameEmpty) {
		return -ENOBUFS;
	}

	if (rx_result != kStatus_NETC_RxTsrResp &&
	    rx_result != kStatus_NETC_RxHRNotZeroFrame &&
	    rx_result != kStatus_Success) {
		LOG_ERR("Error on received frame");
		return -EIO;
	}

#if defined(NETC_SWITCH_NO_TAG_DRIVER_SUPPORT) && defined(CONFIG_PTP_CLOCK_NXP_NETC)
	/* Received response for TX timestamp reference request on DSA conduit port */
	if (rx_result == kStatus_NETC_RxTsrResp) {
		swt_tsr_resp_t tsr = {0};

		result = netc_eth_get_tx_response(dev, &tsr);
		if (result != kStatus_Success) {
			LOG_ERR("Error on received TX timestamp response frame");
			return -ENOBUFS;
		}

		dsa_netc_port_twostep_timestamp(dsa_switch_ctx, tsr.txtsid, tsr.timestamp);
		return ret;
	}
#endif
	/* Receive frame */
	result = EP_ReceiveFrameCopy(&data->handle, 0, rx_frame, length, &attr);
	if (result != kStatus_Success) {
		LOG_ERR("Error on received frame");
		return -EIO;
	}

#ifdef CONFIG_DT_HAS_NXP_IMX_NETC_VSI_ENABLED
	/*
	 * For VSI connected to switch internally. Switch tag will be removed by hardware per RM.
	 * However, the truth is it won't be removed for some frames, like gPTP.
	 * So, we need a workaround to check and remove tag manually.
	 */
	if (cfg->is_vsi && (length > NET_ETH_ADDR_LEN * 2 + NETC_SWITCH_TAG_FORWARD_LEN)) {
		uint16_t *type = (uint16_t *)(&rx_frame[NET_ETH_ADDR_LEN * 2]);

		if (*type == NETC_SWITCH_ETHER_TYPE) {
			rx_frame += NETC_SWITCH_TAG_FORWARD_LEN;
			length -= NETC_SWITCH_TAG_FORWARD_LEN;

			for (int i = 1; i <= (NET_ETH_ADDR_LEN * 2); i++) {
				rx_frame[NET_ETH_ADDR_LEN * 2 - i] =
					data->rx_frame[NET_ETH_ADDR_LEN * 2 - i];
			}
		}
	}
#endif

#if defined(NETC_SWITCH_NO_TAG_DRIVER_SUPPORT)
	if (ctx->dsa_port == DSA_CONDUIT_PORT) {
		iface_dst = dsa_switch_ctx->iface_user[attr.srcPort];
	}
#endif
	/* Copy to pkt */
	pkt = net_pkt_rx_alloc_with_buffer(iface_dst, length, NET_AF_UNSPEC, 0, NETC_TIMEOUT);
	if (pkt == NULL) {
		eth_stats_update_errors_rx(iface_dst);
		return -ENOBUFS;
	}

	ret = net_pkt_write(pkt, rx_frame, length);
	if (ret != 0) {
		eth_stats_update_errors_rx(iface_dst);
		net_pkt_unref(pkt);
		return ret;
	}

#ifdef CONFIG_PTP_CLOCK_NXP_NETC
	if (attr.isTsAvail) {
		const struct device *ptp_dev = netc_eth_get_ptp_clock(dev, data->iface);

#if defined(NETC_SWITCH_NO_TAG_DRIVER_SUPPORT)
		if (ctx->dsa_port == DSA_CONDUIT_PORT) {
			ptp_dev = net_eth_get_ptp_clock(iface_dst);
		}
#endif
		netc_eth_pkt_get_timestamp(pkt, ptp_dev, attr.timestamp);
		net_pkt_set_rx_timestamping(pkt, true);
	}
#endif
	/* Send to upper layer */
	ret = net_recv_data(iface_dst, pkt);
	if (ret < 0) {
		eth_stats_update_errors_rx(iface_dst);
		net_pkt_unref(pkt);
		LOG_ERR("Failed to enqueue frame into rx queue: %d", ret);
	}
	return ret;
}

static void netc_eth_rx_thread(void *arg1, void *unused1, void *unused2)
{
	const struct device *dev = (const struct device *)arg1;

	DEVICE_DT_ASSUME_ANY(dev, nxp_imx_netc_psi, nxp_imx_netc_vsi);

	struct netc_eth_data *data = dev->data;
	int ret;
	int work;

	ARG_UNUSED(unused1);
	ARG_UNUSED(unused2);

	while (1) {
		ret = k_sem_take(&data->rx_sem, K_FOREVER);
		if (ret != 0) {
			LOG_ERR("Take rx_sem error: %d", ret);
			continue;
		}

		work = 0;
		while (netc_eth_rx(dev) != -ENOBUFS) {
			if (++work == CONFIG_ETH_NXP_IMX_RX_BUDGET) {
				/* more work to do, reschedule */
				work = 0;
				k_yield();
			}
		}
	}
}

void netc_eth_tx_coalesce_init(struct netc_eth_data *data)
{
	/* HAL leaves Tx coalescing regs unset: fire after ICPT frames, ICTT timeout. */
	data->handle.hw.si->BDR[0].TBICR1 = ENETC_SI_TBICR1_ICTT(NETC_TX_COALESCE_TICKS);
	data->handle.hw.si->BDR[0].TBICR0 =
		ENETC_SI_TBICR0_ICEN_MASK | ENETC_SI_TBICR0_ICPT(NETC_TX_COALESCE_FRAMES);
}

#ifdef CONFIG_ETH_NXP_IMX_NETC_MSI_GIC

static void netc_tx_isr_handler(const void *arg)
{
	const struct device *dev = (const struct device *)arg;

	DEVICE_DT_ASSUME_ANY(dev, nxp_imx_netc_psi, nxp_imx_netc_vsi);

	struct netc_eth_data *data = dev->data;

	/* Clear both Tx flags (per-frame and threshold). */
	EP_CleanTxIntrFlags(&data->handle, 1, 1);
	k_sem_give(&data->tx_sem);
}

static void netc_rx_isr_handler(const void *arg)
{
	const struct device *dev = (const struct device *)arg;

	DEVICE_DT_ASSUME_ANY(dev, nxp_imx_netc_psi, nxp_imx_netc_vsi);

	struct netc_eth_data *data = dev->data;

	EP_CleanRxIntrFlags(&data->handle, 1);
	k_sem_give(&data->rx_sem);
}

#else /* CONFIG_ETH_NXP_IMX_NETC_MSI_GIC */

static void msgintr_isr(void)
{
	uint32_t irqs = NETC_MSGINTR->MSI[NETC_MSGINTR_CHANNEL].MSIR;

	for (int i = 0; i < NETC_DRV_MAX_INST_SUPPORT; i++) {
		const struct device *dev = netc_dev_list[i];
		const struct netc_eth_config *config;
		struct netc_eth_data *data;

		if (!dev) {
			return;
		}

		config = dev->config;
		data = dev->data;
		/* Transmit interrupt */
		if (irqs & (1 << config->tx_intr_msg_data)) {
			EP_CleanTxIntrFlags(&data->handle, 1, 1);
			k_sem_give(&data->tx_sem);
		}
		/* Receive interrupt */
		if (irqs & (1 << config->rx_intr_msg_data)) {
			EP_CleanRxIntrFlags(&data->handle, 1);
			k_sem_give(&data->rx_sem);
		}
#ifdef CONFIG_DT_HAS_NXP_IMX_NETC_VSI_ENABLED
		/* VSI PSI->VSI message interrupt (e.g. link-status notify) */
		if (config->is_vsi && (irqs & (1 << config->msg_intr_msg_data))) {
			netc_eth_vsi_msg_isr(dev);
		}
#endif
	}

	SDK_ISR_EXIT_BARRIER;
}

/*
 * Write one SI MSI-X table entry with 32-bit stores. The NETC MSI-X table only
 * accepts 32-bit accesses (the HAL writes it word by word, see
 * EP_MSIXSetEntryTable()). A plain store to the 64-bit msgAddr member can
 * compile to STRD, which a Cortex-M7 issues on its 64-bit AXI port as a single
 * 64-bit write, ending in an imprecise bus fault.
 */
static void netc_eth_msix_entry_set(netc_msix_entry_t *entry, uint32_t msg_addr, uint32_t msg_data)
{
	mm_reg_t base = (mm_reg_t)entry;

	sys_write32(msg_addr, base + offsetof(netc_msix_entry_t, msgAddr));
	sys_write32(0U, base + offsetof(netc_msix_entry_t, msgAddr) + sizeof(uint32_t));
	sys_write32(msg_data, base + offsetof(netc_msix_entry_t, msgData));
}

/*
 * Register the device with the shared MSGINTR, point its SI Tx/Rx MSI-X vectors
 * at that line, hook the ISR once, and unmask. msgintr_isr dispatches to every
 * device registered here. The MSI-X function-enable itself lives in the SI
 * function config (EP_Init for the PSI, the PSI owner for the VSI); this only
 * owns the SI-side table.
 */
void netc_eth_msgintr_arm(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, nxp_imx_netc_psi, nxp_imx_netc_vsi);

	const struct netc_eth_config *config = dev->config;
	struct netc_eth_data *data = dev->data;
	uint32_t msg_addr = MSGINTR_GetIntrSelectAddr(NETC_MSGINTR, NETC_MSGINTR_CHANNEL);

	for (int i = 0; i < NETC_DRV_MAX_INST_SUPPORT; i++) {
		if (!netc_dev_list[i]) {
			netc_dev_list[i] = dev;
			break;
		}
	}

	if (!irq_is_enabled(NETC_MSGINTR_IRQ)) {
		IRQ_CONNECT(NETC_MSGINTR_IRQ, 0, msgintr_isr, 0, 0);
		irq_enable(NETC_MSGINTR_IRQ);
	}

	netc_eth_msix_entry_set(&data->handle.hw.msixTable[NETC_TX_MSIX_ENTRY_IDX], msg_addr,
				config->tx_intr_msg_data);
	netc_eth_msix_entry_set(&data->handle.hw.msixTable[NETC_RX_MSIX_ENTRY_IDX], msg_addr,
				config->rx_intr_msg_data);

	EP_MsixSetEntryMask(&data->handle, NETC_TX_MSIX_ENTRY_IDX, false);
	EP_MsixSetEntryMask(&data->handle, NETC_RX_MSIX_ENTRY_IDX, false);

#ifdef CONFIG_DT_HAS_NXP_IMX_NETC_VSI_ENABLED
	/* VSI has a third entry for the PSI->VSI message (link-notify) interrupt. */
	if (config->is_vsi) {
		netc_eth_msix_entry_set(&data->handle.hw.msixTable[NETC_MSG_MSIX_ENTRY_IDX],
					msg_addr, config->msg_intr_msg_data);
		EP_MsixSetEntryMask(&data->handle, NETC_MSG_MSIX_ENTRY_IDX, false);
	}
#endif
}

#endif

int netc_eth_init_common(const struct device *dev)
{
	DEVICE_DT_ASSUME_ANY(dev, nxp_imx_netc_psi, nxp_imx_netc_vsi);

	const struct netc_eth_config *config = dev->config;
	struct netc_eth_data *data = dev->data;
	netc_msix_entry_t msix_entry[config->msix_entry_num];
	netc_rx_bdr_config_t rx_bdr_config = {0};
	netc_tx_bdr_config_t tx_bdr_config = {0};
	netc_bdr_config_t bdr_config = {0};
	ep_config_t ep_config;
	status_t result;

	config->bdr_init(&bdr_config, &rx_bdr_config, &tx_bdr_config);

#ifdef CONFIG_PTP_CLOCK_NXP_NETC
	if (netc_eth_get_ptp_clock(dev, data->iface) != NULL) {
		bdr_config.rxBdrConfig[0].extendDescEn = true;
	}

	/*
	 * For pseudo MAC managing no tag type switch, extended
	 * RX descriptor should be enabled for switch timestamp.
	 */
#if defined(NETC_SWITCH_NO_TAG_DRIVER_SUPPORT)
	if (config->pseudo_mac) {
		bdr_config.rxBdrConfig[0].extendDescEn = true;
	}
#endif
#endif

	/* MSIX entry configuration */
#ifdef CONFIG_ETH_NXP_IMX_NETC_MSI_GIC
	int ret;
	uint64_t msg_addr;
	unsigned int first_intid;

	if (config->msi_dev == NULL) {
		LOG_ERR("MSI device is not configured");
		return -ENODEV;
	}
	ret = its_setup_deviceid(config->msi_dev, config->msi_device_id, config->msix_entry_num);
	if (ret != 0) {
		LOG_ERR("Failed to setup device ID for MSI: %d", ret);
		return ret;
	}
	ret = its_alloc_map_intids(config->msi_dev, config->msi_device_id, 2U, &first_intid);
	if (ret != 0) {
		LOG_ERR("Failed to allocate MSI INTIDs: %d", ret);
		return ret;
	}

	data->tx_intid = first_intid;
	data->rx_intid = first_intid + 1;

	msg_addr = its_get_msi_addr(config->msi_dev);
	msix_entry[NETC_TX_MSIX_ENTRY_IDX].control = kNETC_MsixIntrMaskBit;
	msix_entry[NETC_TX_MSIX_ENTRY_IDX].msgAddr = msg_addr;
	msix_entry[NETC_TX_MSIX_ENTRY_IDX].msgData = NETC_TX_MSIX_ENTRY_IDX;
	msix_entry[NETC_RX_MSIX_ENTRY_IDX].control = kNETC_MsixIntrMaskBit;
	msix_entry[NETC_RX_MSIX_ENTRY_IDX].msgAddr = msg_addr;
	msix_entry[NETC_RX_MSIX_ENTRY_IDX].msgData = NETC_RX_MSIX_ENTRY_IDX;

	if (!irq_is_enabled(data->tx_intid)) {
		irq_connect_dynamic(data->tx_intid, 0, netc_tx_isr_handler, dev, 0);
		irq_enable(data->tx_intid);
	}
	if (!irq_is_enabled(data->rx_intid)) {
		irq_connect_dynamic(data->rx_intid, 0, netc_rx_isr_handler, dev, 0);
		irq_enable(data->rx_intid);
	}
#else
	msix_entry[NETC_TX_MSIX_ENTRY_IDX].control = kNETC_MsixIntrMaskBit;
	msix_entry[NETC_RX_MSIX_ENTRY_IDX].control = kNETC_MsixIntrMaskBit;
#endif

	/* Endpoint configuration. */
	EP_GetDefaultConfig(&ep_config);
	ep_config.si = config->si_idx;
	ep_config.siConfig.txRingUse = 1;
	ep_config.siConfig.rxRingUse = 1;
	ep_config.siConfig.vlanCtrl = kNETC_ENETC_StanCVlan | kNETC_ENETC_StanSVlan;
	ep_config.userData = data;
	ep_config.reclaimCallback = NULL;
	ep_config.msixEntry = &msix_entry[0];
	ep_config.entryNum = config->msix_entry_num;
	ep_config.port.ethMac.miiMode = config->phy_mode;
	ep_config.port.ethMac.miiSpeed = kNETC_MiiSpeed100M;
	ep_config.port.ethMac.miiDuplex = kNETC_MiiFullDuplex;
	/* Buffers/BD rings are non-cacheable; skip HAL cache ops (DSB still runs). */
	ep_config.rxCacheMaintain = false;
	ep_config.txCacheMaintain = false;

	if (net_eth_mac_load(&config->mac_config, data->mac_addr) == -ENODATA) {
		LOG_WRN("No MAC address in the device tree; set local-mac-address or "
			"zephyr,random-mac-address");
	}

	result = EP_Init(&data->handle, &data->mac_addr[0], &ep_config, &bdr_config);
	if (result != kStatus_Success) {
		return -ENOBUFS;
	}

	/*
	 * For management ENETC, the SI 0 hardware Tx ring index 0 should be used for
	 * direct switch enqueue feature.
	 * hal enetc driver reserved ring 0 for hal switch driver, so re-enable it here.
	 */
	if (config->pseudo_mac) {
		if (NETC_SIConfigTxBDR(data->handle.hw.si, 0, &tx_bdr_config) != kStatus_Success) {
			return -ENOBUFS;
		}
	}

	netc_eth_tx_coalesce_init(data);

#ifdef CONFIG_ETH_NXP_IMX_NETC_MSI_GIC
	/* Unmask MSIX message interrupt. */
	EP_MsixSetEntryMask(&data->handle, NETC_TX_MSIX_ENTRY_IDX, false);
	EP_MsixSetEntryMask(&data->handle, NETC_RX_MSIX_ENTRY_IDX, false);
#else
	/* Point the SI MSI-X table at the shared MSGINTR, hook the ISR, unmask. */
	netc_eth_msgintr_arm(dev);
#endif

	k_sem_init(&data->tx_sem, 0, 1);

	k_sem_init(&data->rx_sem, 0, 1);
	k_thread_create(&data->rx_thread, data->rx_thread_stack,
			K_KERNEL_STACK_SIZEOF(data->rx_thread_stack), netc_eth_rx_thread,
			(void *)dev, NULL, NULL, K_PRIO_COOP(CONFIG_ETH_NXP_IMX_RX_THREAD_PRIO), 0,
			K_NO_WAIT);
	k_thread_name_set(&data->rx_thread, "netc_eth_rx");

	return 0;
}

/* Reclaim completed Tx BDs, recycling their ring slots. */
static void netc_eth_tx_reclaim(const struct device *dev)
{
	struct netc_eth_data *data = dev->data;
	netc_tx_frame_info_t *frame_info;

	do {
		frame_info = EP_ReclaimTxDescCommon(&data->handle, &data->handle.txBdRing[0], 0,
						    true);
		if (frame_info != NULL) {
			if (frame_info->status != kNETC_EPTxSuccess) {
				eth_stats_update_errors_tx(data->iface);
			}
			memset(frame_info, 0, sizeof(netc_tx_frame_info_t));
		}
	} while (frame_info != NULL);
}

/*
 * Submit one frame to Tx ring 0. DSA passes a caller-built BD carrying the
 * egress port (EP_SendFrameCommon); otherwise EP_SendFrame honours ep_tx_opt.
 */
static status_t netc_eth_tx_submit(struct netc_eth_data *data, netc_frame_struct_t *frame,
				   netc_tx_bd_t *txDesc, ep_tx_opt *opt)
{
#if defined(NETC_SWITCH_NO_TAG_DRIVER_SUPPORT)
	if (txDesc != NULL) {
		return EP_SendFrameCommon(&data->handle, &data->handle.txBdRing[0], 0, frame, NULL,
					  txDesc, data->handle.cfg.txCacheMaintain);
	}
#else
	ARG_UNUSED(txDesc);
#endif
	return EP_SendFrame(&data->handle, 0, frame, NULL, opt);
}

int netc_eth_tx(const struct device *dev, struct net_pkt *pkt)
{
	DEVICE_DT_ASSUME_ANY(dev, nxp_imx_netc_psi, nxp_imx_netc_vsi);

	struct netc_eth_data *data = dev->data;
	netc_buffer_struct_t buff;
	netc_frame_struct_t frame = {.buffArray = &buff, .length = 1};
	struct net_if *iface_dst;
	size_t pkt_len = net_pkt_get_len(pkt);
	uint16_t slot;
#if defined(NETC_SWITCH_NO_TAG_DRIVER_SUPPORT)
	struct ethernet_context *eth_ctx = net_if_l2_data(data->iface);
#endif
#if !defined(CONFIG_DSA_NXP_IMX_NETC) || defined(NETC_SWITCH_NO_TAG_DRIVER_SUPPORT) || \
	defined(CONFIG_PTP_CLOCK_NXP_NETC)
	const struct netc_eth_config *cfg = dev->config;
#endif
	status_t result;
	int ret;
	ep_tx_opt opt = {0};
#ifdef CONFIG_PTP_CLOCK_NXP_NETC
	bool req_ts = false;
#endif

	__ASSERT(pkt, "Packet pointer is NULL");

	iface_dst = data->iface;

	if (pkt_len > CONFIG_ETH_NXP_IMX_TX_RING_BUF_SIZE) {
		LOG_ERR("Frame length %zu exceeds tx buffer size", pkt_len);
		eth_stats_update_errors_tx(iface_dst);
		return -EMSGSIZE;
	}

	/*
	 * Pseudo MAC connects to internal switch port.
	 * 1. For DSA not enabled, pseudo MAC is not used.
	 * 2. For DSA no tag type, transfer to dest port.
	 * 2. For DSA tag type, just use unchanged driver.
	 */
#if !defined(CONFIG_DSA_NXP_IMX_NETC)
	if (cfg->pseudo_mac) {
		return -ENOSYS;
	}
#elif defined(NETC_SWITCH_NO_TAG_DRIVER_SUPPORT)
	if (cfg->pseudo_mac) {
		/* DSA conduit port not used */
		if (eth_ctx->dsa_port != DSA_CONDUIT_PORT) {
			return -ENOSYS;
		}
		/* DSA driver redirects the iface */
		iface_dst = pkt->iface;
	}
#endif

#ifdef CONFIG_PTP_CLOCK_NXP_NETC
	if (net_pkt_is_tx_timestamping(pkt) &&
	    (netc_eth_get_ptp_clock(dev, data->iface) != NULL)) {
		opt.flags |= kEP_TX_OPT_REQ_TS;
		req_ts = true;
	}
#endif

	/* Copy into the current ring slot's buffer; it stays valid until reclaim. */
	slot = data->handle.txBdRing[0].producerIndex;
	buff.buffer = data->tx_buff[slot];
	buff.length = (uint16_t)pkt_len;
	ret = net_pkt_read(pkt, buff.buffer, pkt_len);
	if (ret) {
		LOG_ERR("Failed to copy packet to tx buffer: %d", ret);
		ret = -ENOBUFS;
		goto error;
	}

#if defined(NETC_SWITCH_NO_TAG_DRIVER_SUPPORT)
	netc_tx_bd_t txDesc[2] = {0};
	netc_tx_bd_t *txbd = NULL;

	if (eth_ctx->dsa_port == DSA_CONDUIT_PORT) {
		const struct dsa_port_config *port_cfg = net_if_get_device(iface_dst)->config;
		const int dst_port = port_cfg->port_idx;

		txDesc[0].standard.flags = NETC_SI_TXDESCRIP_RD_FLQ(2) |
					   NETC_SI_TXDESCRIP_RD_SMSO_MASK |
					   NETC_SI_TXDESCRIP_RD_PORT(dst_port);
#ifdef CONFIG_PTP_CLOCK_NXP_NETC
		if (net_pkt_is_tx_timestamping(pkt)) {
			txDesc[0].standard.flags |= NETC_SI_TXDESCRIP_RD_TSR_MASK;
			req_ts = true;
		}
#endif
		txbd = &txDesc[0];
	}
#else
	netc_tx_bd_t *txbd = NULL;
#endif

	/* Full ring (kStatus_Busy): reclaim and retry, then block on tx_sem, don't drop. */
	result = netc_eth_tx_submit(data, &frame, txbd, &opt);
	while (result == kStatus_Busy) {
		netc_eth_tx_reclaim(dev);
		result = netc_eth_tx_submit(data, &frame, txbd, &opt);
		if (result == kStatus_Busy) {
			k_sem_take(&data->tx_sem, K_FOREVER);
		}
	}
	if (result != kStatus_Success) {
		LOG_ERR("Failed to tx frame");
		ret = -EIO;
		goto error;
	}

#ifdef CONFIG_PTP_CLOCK_NXP_NETC
	/* Busy-wait for this frame's completion, then read its egress timestamp. */
	if (req_ts) {
		netc_tx_frame_info_t *frame_info;
		k_timepoint_t deadline = sys_timepoint_calc(NETC_TIMEOUT);
		bool stamped = false;

		do {
			frame_info = EP_ReclaimTxDescCommon(&data->handle,
							    &data->handle.txBdRing[0], 0, true);
			if (frame_info != NULL) {
				/* Endpoint timestamp */
				if (frame_info->isTsAvail &&
				    ((opt.flags & (uint32_t)kEP_TX_OPT_REQ_TS) != 0U)) {
					netc_eth_pkt_get_timestamp(pkt, cfg->ptp_clock,
								   frame_info->timestamp);
					net_if_add_tx_timestamp(pkt);
					stamped = true;
				}
#if defined(NETC_SWITCH_NO_TAG_DRIVER_SUPPORT)
				/* DSA conduit timestamp */
				if (eth_ctx->dsa_port == DSA_CONDUIT_PORT &&
				    frame_info->isTxTsIdAvail) {
					dsa_netc_port_txtsid(net_if_get_device(iface_dst),
							     frame_info->txtsid);
					stamped = true;
				}
#endif
				memset(frame_info, 0, sizeof(netc_tx_frame_info_t));
			}
		} while (!stamped && !sys_timepoint_expired(deadline));
	}
#endif

	ret = 0;
error:
	return ret;
}

enum ethernet_hw_caps netc_eth_get_capabilities(const struct device *dev __maybe_unused,
						struct net_if *iface __maybe_unused)
{
	uint32_t caps;

	caps = (ETHERNET_LINK_10BASE | ETHERNET_LINK_100BASE | ETHERNET_LINK_1000BASE |
		ETHERNET_HW_RX_CHKSUM_OFFLOAD
#if defined(CONFIG_NET_VLAN)
		| ETHERNET_HW_VLAN
#endif
#if defined(CONFIG_NET_PROMISCUOUS_MODE)
		| ETHERNET_PROMISC_MODE
#endif
	);

	return caps;
}

#if defined(CONFIG_NET_STATISTICS_ETHERNET)
struct net_stats_eth *netc_eth_get_stats(const struct device *dev, struct net_if *iface __unused)
{
	DEVICE_DT_ASSUME_ANY(dev, nxp_imx_netc_psi, nxp_imx_netc_vsi);

	struct netc_eth_data *data = dev->data;
	const struct netc_eth_config *cfg = dev->config;

#ifdef CONFIG_DT_HAS_NXP_IMX_NETC_VSI_ENABLED
	/* Stats are only available once the VSI is fully ready. */
	if (cfg->is_vsi && !data->si_ready) {
		return &data->stats;
	}
#else
	ARG_UNUSED(cfg);
#endif

	/* SITDFCR counts frames discarded on this SI's transmit path. */
#ifdef ENETC_SI_SITDFCR_COUNT_MASK
	data->stats.tx_dropped = data->handle.hw.si->SITDFCR;
#endif

	return &data->stats;
}
#endif /* CONFIG_NET_STATISTICS_ETHERNET */

int netc_eth_set_config(const struct device *dev, struct net_if *iface __unused,
			enum ethernet_config_type type, const struct ethernet_config *config)
{
	DEVICE_DT_ASSUME_ANY(dev, nxp_imx_netc_psi, nxp_imx_netc_vsi);

	struct netc_eth_data *data = dev->data;
	const struct netc_eth_config *cfg = dev->config;
	status_t result;
	int ret = 0;

	switch (type) {
	case ETHERNET_CONFIG_TYPE_MAC_ADDRESS:
		/* Set new Ethernet MAC address and register it with the upper layer */
		memcpy(data->mac_addr, config->mac_address.addr, sizeof(data->mac_addr));
		result = EP_SetPrimaryMacAddr(&data->handle, (uint8_t *)data->mac_addr);
		if (result != kStatus_Success) {
			LOG_ERR("PHY device (%p) is not ready, cannot init iface", cfg->phy_dev);
			ret = -ENOTSUP;
			break;
		}
		LOG_INF("SI%d MAC set to: %02x:%02x:%02x:%02x:%02x:%02x", getSiIdx(cfg->si_idx),
			data->mac_addr[0], data->mac_addr[1], data->mac_addr[2], data->mac_addr[3],
			data->mac_addr[4], data->mac_addr[5]);
		break;
#if defined(CONFIG_NET_PROMISCUOUS_MODE)
	case ETHERNET_CONFIG_TYPE_PROMISC_MODE:
		if (config->promisc_mode) {
			NETC_EnetcEnablePromiscuous(data->handle.hw.base, 0, true, true);
		} else {
			NETC_EnetcEnablePromiscuous(data->handle.hw.base, 0, false, false);
		}
		break;
#endif
	default:
		ret = -ENOTSUP;
		break;
	}

	return ret;
}
