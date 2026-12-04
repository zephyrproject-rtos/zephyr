/*
 * SPDX-FileCopyrightText: 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/net/dsa_core.h>
#include <zephyr/net/dsa_tag.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/ztest.h>

#include "dsa_tag_test.h"

/* The tag protocol that the scenario enables, which has its tests in a file of its own */
#if defined(CONFIG_DSA_TAG_PROTOCOL_KSZ9477)
#include "dsa_tag_ksz.h"
#define TEST_TAG DSA_TAG_GET(ksz9477)
#else
#error "The scenario enables no tag protocol to test"
#endif

#define CONDUIT_NODE DT_NODELABEL(conduit)
#define SWITCH_NODE  DT_PATH(switch)

/* Conduit Ethernet controller, which keeps the last frame it was asked to send */

static void conduit_iface_init(struct net_if *iface)
{
	static const uint8_t mac[] = {0x02, 0x00, 0x5e, 0x00, 0x53, 0x01};

	net_if_set_link_addr(iface, (uint8_t *)mac, sizeof(mac), NET_LINK_ETHERNET);
	ethernet_init(iface);
}

static int conduit_send(const struct device *dev, struct net_pkt *pkt)
{
	struct conduit_data *data = dev->data;
	size_t len = net_pkt_get_len(pkt);

	if (len > sizeof(data->frame)) {
		return -EMSGSIZE;
	}

	if (net_pkt_read(pkt, data->frame, len) != 0) {
		return -EIO;
	}

	data->frame_len = len;

	return 0;
}

static enum ethernet_hw_caps conduit_get_capabilities(const struct device *dev,
						      struct net_if *iface)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);

	return ETHERNET_PROMISC_MODE;
}

static int conduit_set_config(const struct device *dev, struct net_if *iface,
			      enum ethernet_config_type type, const struct ethernet_config *config)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(iface);
	ARG_UNUSED(config);

	return (type == ETHERNET_CONFIG_TYPE_PROMISC_MODE) ? 0 : -ENOTSUP;
}

static DEVICE_API(ethernet, conduit_api) = {
	.iface_api.init = conduit_iface_init,
	.get_capabilities = conduit_get_capabilities,
	.set_config = conduit_set_config,
	.send = conduit_send,
};

struct conduit_data conduit_sent;

ETH_NET_DEVICE_DT_DEFINE(CONDUIT_NODE, NULL, NULL, &conduit_sent, NULL, CONFIG_ETH_INIT_PRIORITY,
			 &conduit_api, NET_ETH_MTU);

/* Switch without hardware. The tag protocol of its CPU port is what is tested. */

#define DT_DRV_COMPAT vnd_dsa_switch

/* The switch has nothing to set up */
static const struct dsa_api test_switch_api;

#define TEST_PORT_INST_INIT(port, n)                                                               \
	static const struct dsa_port_config test_port_##n##_##port##_config = {                    \
		.mcfg = NET_ETH_MAC_DT_CONFIG_INIT(port),                                          \
		.port_idx = DT_REG_ADDR(port),                                                     \
		.phy_dev = DEVICE_DT_GET_OR_NULL(DT_PHANDLE(port, phy_handle)),                    \
		.phy_conn_type = DSA_PORT_PHY_CONN_TYPE(port),                                     \
		.tag = COND_CODE_1(DT_NODE_HAS_PROP(port, ethernet), (TEST_TAG), (NULL)),          \
		.ethernet_connection = DEVICE_DT_GET_OR_NULL(DT_PHANDLE(port, ethernet)),          \
	};                                                                                         \
	DSA_PORT_INST_INIT(port, n, &test_port_##n##_##port##_config)

DSA_SWITCH_INST_INIT(0, &test_switch_api, NULL, TEST_PORT_INST_INIT);

struct net_if *conduit_iface(void)
{
	return net_if_lookup_by_dev(DEVICE_DT_GET(CONDUIT_NODE));
}

#define TEST_PORT_DEV(node, port, dev)                                                             \
	if (DT_REG_ADDR(node) == (port)) {                                                         \
		dev = DEVICE_DT_GET(node);                                                         \
	}

const struct device *port_dev(uint8_t port)
{
	const struct device *dev = NULL;

	DT_FOREACH_CHILD_STATUS_OKAY_VARGS(SWITCH_NODE, TEST_PORT_DEV, port, dev)

	return dev;
}

void fill_frame(uint8_t *frame, size_t len, const uint8_t *dst)
{
	static const uint8_t src[] = {0x02, 0x00, 0x5e, 0x00, 0x53, 0x02};

	for (size_t i = 0; i < len; i++) {
		/* Never zero, to tell the frame from the padding */
		frame[i] = (uint8_t)(i % 255U) + 1U;
	}

	memcpy(frame, dst, NET_ETH_ADDR_LEN);
	memcpy(&frame[NET_ETH_ADDR_LEN], src, sizeof(src));
}

struct net_pkt *recv_pkt(size_t len, const uint8_t *tail, size_t tail_len, size_t spare)
{
	static const uint8_t dst[] = {0x02, 0x00, 0x5e, 0x00, 0x53, 0x03};
	static uint8_t frame[NET_ETH_MAX_FRAME_SIZE];
	struct net_pkt *pkt;

	fill_frame(frame, len, dst);

	pkt = net_pkt_rx_alloc_with_buffer(conduit_iface(), len + tail_len + spare, NET_AF_UNSPEC,
					   0, K_NO_WAIT);
	zassert_not_null(pkt);
	zassert_ok(net_pkt_write(pkt, frame, len));
	zassert_ok(net_pkt_write(pkt, tail, tail_len));

	return pkt;
}
