/*
 * Copyright (c) 2018-2019 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT intel_e1000

#define LOG_MODULE_NAME eth_e1000
#define LOG_LEVEL CONFIG_ETHERNET_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(LOG_MODULE_NAME);

#include <sys/types.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/internal/mm.h>
#include <zephyr/net/ethernet.h>
#include <ethernet/eth_stats.h>
#include <zephyr/drivers/pcie/pcie.h>
#include <zephyr/irq.h>
#include "eth_e1000_priv.h"

#define E1000_TX_TIMEOUT_US (100U * USEC_PER_MSEC)

#if defined(CONFIG_ETH_E1000_PTP_CLOCK)
#include <zephyr/drivers/ptp_clock.h>

#define PTP_INST_NODEID(n) DT_INST_CHILD(n, ptp)
#endif

#if defined(CONFIG_ETH_E1000_VERBOSE_DEBUG)
#define hexdump(_buf, _len, fmt, args...)				\
({									\
	const size_t STR_SIZE = 80;					\
	char _str[STR_SIZE];						\
									\
	snprintk(_str, STR_SIZE, "%s: " fmt, __func__, ## args);	\
									\
	LOG_HEXDUMP_DBG(_buf, _len, _str);			\
})
#else
#define hexdump(args...)
#endif

static const char *e1000_reg_to_string(enum e1000_reg_t r)
{
#define _(_x)	case _x: return #_x
	switch (r) {
	_(CTRL);
	_(ICR);
	_(ICS);
	_(IMS);
	_(RCTL);
	_(TCTL);
	_(RDBAL);
	_(RDBAH);
	_(RDLEN);
	_(RDH);
	_(RDT);
	_(TDBAL);
	_(TDBAH);
	_(TDLEN);
	_(TDH);
	_(TDT);
	_(RAL);
	_(RAH);
	_(ITR);
	}
#undef _
	LOG_ERR("Unsupported register: 0x%x", r);
	k_oops();
	return NULL;
}

static struct net_if *get_iface(struct e1000_dev *ctx)
{
	return ctx->iface;
}

static enum ethernet_hw_caps e1000_caps(const struct device *dev, struct net_if *iface __unused)
{
	return
#if defined(CONFIG_NET_VLAN)
		ETHERNET_HW_VLAN |
#endif
		ETHERNET_LINK_10BASE | ETHERNET_LINK_100BASE |
		ETHERNET_LINK_1000BASE |
		/* The driver does not really support TXTIME atm but mark
		 * it to support it so that we can test the txtime sample.
		 */
		ETHERNET_TXTIME;
}

#if defined(CONFIG_ETH_E1000_PTP_CLOCK)
static const struct device *e1000_get_ptp_clock(const struct device *dev,
						struct net_if *iface __unused)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct e1000_dev *ctx = dev->data;

	return ctx->ptp_clock;
}
#endif

static int e1000_tx(struct e1000_dev *dev, void *buf, size_t len)
{
	hexdump(buf, len, "%zu byte(s)", len);

	dev->tx[dev->next_tx_desc].addr = k_mem_phys_addr(buf);
	dev->tx[dev->next_tx_desc].len = len;
	dev->tx[dev->next_tx_desc].cmd = TDESC_EOP | TDESC_IFCS | TDESC_RS;
	dev->tx[dev->next_tx_desc].sta = 0;

	uint32_t old_tx_desc = dev->next_tx_desc;

	dev->pending_tx_desc = old_tx_desc;
	dev->tx_pending = true;
	dev->next_tx_desc = (dev->next_tx_desc + 1) % CONFIG_ETH_E1000_TX_QUEUE_SIZE;
	iow32(dev, TDT, dev->next_tx_desc);

	if (!WAIT_FOR((dev->tx[old_tx_desc].sta & TDESC_STA_DD) != 0U, E1000_TX_TIMEOUT_US,
		      k_usleep(10))) {
		LOG_ERR("TX descriptor %u timed out", old_tx_desc);
		return -ETIMEDOUT;
	}

	dev->tx_pending = false;
	LOG_DBG("tx.sta: 0x%02hx", dev->tx[old_tx_desc].sta);

	return (dev->tx[old_tx_desc].sta & TDESC_STA_DD) ? 0 : -EIO;
}

static int e1000_send(const struct device *ddev, struct net_pkt *pkt)
{
	DEVICE_DT_INST_ASSUME_ANY(ddev);

	struct e1000_dev *dev = ddev->data;
	size_t len = net_pkt_get_len(pkt);

	if (dev->tx_pending) {
		if ((dev->tx[dev->pending_tx_desc].sta & TDESC_STA_DD) == 0U) {
			return -EBUSY;
		}

		dev->tx_pending = false;
	}

	if (len > sizeof(dev->txb[dev->next_tx_desc])) {
		return -EMSGSIZE;
	}

	if (net_pkt_read(pkt, dev->txb[dev->next_tx_desc], len) != 0) {
		return -EIO;
	}

	return e1000_tx(dev, dev->txb[dev->next_tx_desc], len);
}

static struct net_pkt *e1000_rx(struct e1000_dev *dev)
{
	struct net_pkt *pkt = NULL;
	void *buf;
	ssize_t len;

	LOG_DBG("rx.sta: 0x%02hx", dev->rx[dev->next_rx_desc].sta);

	if (!(dev->rx[dev->next_rx_desc].sta & RDESC_STA_DD)) {
		return NULL;
	}

	buf = dev->rxb[dev->next_rx_desc];
	len = dev->rx[dev->next_rx_desc].len - 4;

	if (len <= 0) {
		LOG_ERR("Invalid RX descriptor length: %hu", dev->rx[dev->next_rx_desc].len);
		goto err;
	}

	hexdump(buf, len, "%zd byte(s)", len);

	pkt = net_pkt_rx_alloc_with_buffer(dev->iface, len, NET_AF_UNSPEC, 0,
					   K_NO_WAIT);
	if (!pkt) {
		LOG_ERR("Out of buffers");
		goto err;
	}

	if (net_pkt_write(pkt, buf, len)) {
		LOG_ERR("Out of memory for received frame");
		net_pkt_unref(pkt);
		pkt = NULL;
	} else {
		goto out;
	}

err:
	eth_stats_update_errors_rx(get_iface(dev));
out:
	dev->rx[dev->next_rx_desc].sta = 0;
	iow32(dev, RDT, dev->next_rx_desc);
	dev->next_rx_desc = (dev->next_rx_desc + 1) % CONFIG_ETH_E1000_RX_QUEUE_SIZE;

	return pkt;
}

static void e1000_isr(const struct device *ddev)
{
	DEVICE_DT_INST_ASSUME_ANY(ddev);

	struct e1000_dev *dev = ddev->data;
	uint32_t icr = ior32(dev, ICR); /* Cleared upon read */

	icr &= ior32(dev, IMS);
	icr &= ~(ICR_TXDW | ICR_TXQE);

	if (icr & (ICR_RXO | ICR_RXDMT0 | ICR_RXT0)) {
		struct net_pkt *pkt = NULL;

		while ((pkt = e1000_rx(dev))) {
			if (net_recv_data(get_iface(dev), pkt) < 0) {
				net_pkt_unref(pkt);
				eth_stats_update_errors_rx(get_iface(dev));
			}
		}

		icr &= ~(ICR_RXO | ICR_RXDMT0 | ICR_RXT0);
	}

	if (icr) {
		LOG_ERR("Unhandled interrupt, ICR: 0x%x", icr);
	}
}


int e1000_probe(const struct device *ddev)
{
	DEVICE_DT_INST_ASSUME_ANY(ddev);

	/* PCI ID is decoded into REG_SIZE */
	struct e1000_dev *dev = ddev->data;
	uint32_t ral, rah;
	struct pcie_bar mbar;
	uint64_t tx_addr = k_mem_phys_addr((void *)dev->tx);
	uint64_t rx_addr = k_mem_phys_addr((void *)dev->rx);

	if (dev->pcie->bdf == PCIE_BDF_NONE) {
		return -ENODEV;
	}

	pcie_probe_mbar(dev->pcie->bdf, 0, &mbar);
	pcie_set_cmd(dev->pcie->bdf, PCIE_CONF_CMDSTAT_MEM |
		     PCIE_CONF_CMDSTAT_MASTER, true);

	device_map(&dev->address, mbar.phys_addr, mbar.size,
		   K_MEM_CACHE_NONE);

	/* Setup TX descriptors */

	iow32(dev, TDBAL, (uint32_t)tx_addr);
	iow32(dev, TDBAH, (uint32_t)(tx_addr >> 32));
	iow32(dev, TDLEN, (uint32_t)(CONFIG_ETH_E1000_TX_QUEUE_SIZE * sizeof(struct e1000_tx)));

	iow32(dev, TDH, 0);
	iow32(dev, TDT, 0);
	dev->next_tx_desc = 0;
	dev->tx_pending = false;

	iow32(dev, TCTL, TCTL_EN | TCTL_PSP);

	/* Setup RX descriptors */

	for (int i = 0; i < CONFIG_ETH_E1000_RX_QUEUE_SIZE; i++) {
		dev->rx[i].addr = k_mem_phys_addr(dev->rxb[i]);
		dev->rx[i].len = sizeof(dev->rxb[i]);
	}

	iow32(dev, RDBAL, (uint32_t)rx_addr);
	iow32(dev, RDBAH, (uint32_t)(rx_addr >> 32));
	iow32(dev, RDLEN, (uint32_t)(CONFIG_ETH_E1000_RX_QUEUE_SIZE * sizeof(struct e1000_rx)));

	iow32(dev, RDH, 0);
	iow32(dev, RDT, CONFIG_ETH_E1000_RX_QUEUE_SIZE - 1);
	dev->next_rx_desc = 0;

	iow32(dev, IMS, IMS_RXDMT0 | IMS_RXO | IMS_RXT0);

	ral = ior32(dev, RAL);
	rah = ior32(dev, RAH);

	memcpy(dev->mac, &ral, 4);
	memcpy(dev->mac + 4, &rah, 2);

	return 0;
}

BUILD_ASSERT(DT_INST_IRQN(0) != PCIE_IRQ_DETECT,
	     "Dynamic IRQ allocation is not supported");

static void e1000_iface_init(struct net_if *iface)
{
	const struct device *ddev = net_if_get_device(iface);

	DEVICE_DT_INST_ASSUME_ANY(ddev);

	struct e1000_dev *dev = ddev->data;
	const struct e1000_config *config = ddev->config;

	dev->iface = iface;

	/* Do the phy link up only once */
	config->config_func(dev);

	ethernet_init(iface);

	net_if_set_link_addr(iface, dev->mac, sizeof(dev->mac),
			     NET_LINK_ETHERNET);

	LOG_DBG("done");
}

#if defined(CONFIG_NET_STATISTICS_ETHERNET)
static struct net_stats_eth *get_stats(const struct device *dev, struct net_if *iface __unused)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct e1000_dev *ctx = dev->data;

	return &ctx->stats;
}
#endif

static DEVICE_API(ethernet, e1000_api) = {
	.iface_api.init		= e1000_iface_init,
#if defined(CONFIG_ETH_E1000_PTP_CLOCK)
	.get_ptp_clock		= e1000_get_ptp_clock,
#endif
#if defined(CONFIG_NET_STATISTICS_ETHERNET)
	.get_stats = get_stats,
#endif
	.get_capabilities	= e1000_caps,
	.send			= e1000_send,
};

#define E1000_DT_INST_IRQ_FLAGS(inst)					\
	COND_CODE_1(DT_INST_IRQ_HAS_CELL(inst, flags),			\
		    (DT_INST_IRQ(inst, flags)),				\
		    (DT_INST_IRQ(inst, flags)))

#define E1000_PCI_INIT(inst)						\
	DEVICE_PCIE_INST_DECLARE(inst);					\
									\
	static struct e1000_dev dev_##inst = {				\
		DEVICE_PCIE_INST_INIT(inst, pcie),			\
	};								\
									\
	static void e1000_config_##inst(const struct e1000_dev *dev)	\
	{								\
		IRQ_CONNECT(DT_INST_IRQN(inst),				\
			    DT_INST_IRQ(inst, priority),		\
			    e1000_isr, DEVICE_DT_INST_GET(inst),	\
			    E1000_DT_INST_IRQ_FLAGS(inst));		\
									\
		irq_enable(DT_INST_IRQN(inst));				\
									\
		uint32_t ctrl = ior32(dev, CTRL);			\
									\
		iow32(dev, CTRL, ctrl | CTRL_SLU);			\
		iow32(dev, RCTL, RCTL_EN | RCTL_MPE | RCTL_BAM |		\
		      DT_INST_PROP(inst, rdmts) << RDMTS_OFFSET);	\
		iow32(dev, ITR, DT_INST_PROP(inst, itr) & (uint32_t)GENMASK(15, 0)); \
	}								\
									\
	static const struct e1000_config config_##inst = {		\
		.config_func = e1000_config_##inst,			\
	};								\
									\
	ETH_NET_DEVICE_DT_INST_DEFINE(inst,				\
				      e1000_probe,			\
				      NULL,				\
				      &dev_##inst,			\
				      &config_##inst,			\
				      CONFIG_ETH_INIT_PRIORITY,		\
				      &e1000_api,			\
				      NET_ETH_MTU);

DT_INST_FOREACH_STATUS_OKAY(E1000_PCI_INIT);

#if defined(CONFIG_ETH_E1000_PTP_CLOCK)
struct ptp_context {
	struct e1000_dev *eth_context;

	/* Simulate the clock. This is only for testing.
	 * The value is in nanoseconds
	 */
	uint64_t clock_time;
};

static int ptp_clock_e1000_set(const struct device *dev,
			       struct net_ptp_time *tm)
{
	struct ptp_context *ptp_context = dev->data;

	/* TODO: Set the clock real value here */
	ptp_context->clock_time = tm->second * NSEC_PER_SEC + tm->nanosecond;

	return 0;
}

static int ptp_clock_e1000_get(const struct device *dev,
			       struct net_ptp_time *tm)
{
	struct ptp_context *ptp_context = dev->data;

	/* TODO: Get the clock value */
	tm->second = ptp_context->clock_time / NSEC_PER_SEC;
	tm->nanosecond = ptp_context->clock_time - tm->second * NSEC_PER_SEC;

	return 0;
}

static int ptp_clock_e1000_adjust(const struct device *dev, int increment)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(increment);

	/* TODO: Implement clock adjustment */

	return 0;
}

/* A rate offset of 100 % in scaled ppm */
#define E1000_PTP_SCALED_PPM_FULL (1000000 * PTP_CLOCK_SCALED_PPM_ONE)

static int ptp_clock_e1000_adjust_rate(const struct device *dev, int64_t scaled_ppm)
{
	const int hw_inc = NSEC_PER_SEC / CONFIG_ETH_E1000_PTP_CLOCK_SRC_HZ;
	const int64_t max_ppm = E1000_PTP_SCALED_PPM_FULL / (2 * hw_inc);
	struct ptp_context *ptp_context = dev->data;
	struct e1000_dev *context = ptp_context->eth_context;
	int corr;
	int32_t mul;
	uint64_t val;
	uint64_t abs_ppm;

	/* Limit possible rate offset to 1 / (2 * hw_inc). */
	if ((scaled_ppm > max_ppm) || (scaled_ppm < -max_ppm)) {
		return -EINVAL;
	}

	/*
	 * The increment is corrected by 1 ns every val timer clocks, which
	 * makes up for the rate offset if val = 1 / (hw_inc * rate offset).
	 */
	if (scaled_ppm < 0) {
		abs_ppm = (uint64_t)(-scaled_ppm);
		corr = hw_inc - 1;
		val = E1000_PTP_SCALED_PPM_FULL / (hw_inc * abs_ppm);
	} else if (scaled_ppm > 0) {
		abs_ppm = (uint64_t)scaled_ppm;
		corr = hw_inc + 1;
		val = E1000_PTP_SCALED_PPM_FULL / (hw_inc * abs_ppm);
	} else {
		val = 0;
		corr = hw_inc;
	}

	if (val >= INT32_MAX) {
		/* Value is too high.
		 * It is not possible to adjust the rate of the clock.
		 */
		mul = 0;
	} else {
		mul = val;
	}

	/* TODO: Adjust the clock here */

	return 0;
}

static DEVICE_API(ptp_clock, api) = {
	.set = ptp_clock_e1000_set,
	.get = ptp_clock_e1000_get,
	.adjust = ptp_clock_e1000_adjust,
	.adjust_rate = ptp_clock_e1000_adjust_rate,
};

static int ptp_e1000_init(const struct device *port)
{
	struct ptp_context *ptp_context = port->data;
	struct e1000_dev *context = ptp_context->eth_context;

	context->ptp_clock = port;
	ptp_context->clock_time = k_ticks_to_ns_floor64(k_uptime_ticks());

	return 0;
}

#define E1000_PTP_INIT(inst)						\
	static struct ptp_context ptp_e1000_context_##inst = {		\
		.eth_context = DEVICE_DT_INST_GET(inst)->data,		\
	};								\
									\
	DEVICE_DEFINE(e1000_ptp_clock, PTP_CLOCK_NAME,			\
		      ptp_e1000_init, NULL,				\
		      &ptp_e1000_context_##inst, NULL, POST_KERNEL,	\
		      CONFIG_APPLICATION_INIT_PRIORITY, &api);

DT_INST_FOREACH_STATUS_OKAY(E1000_PTP_INIT);

#endif /* CONFIG_ETH_E1000_PTP_CLOCK */
