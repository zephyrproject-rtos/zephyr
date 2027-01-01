/*
 * SPDX-FileCopyrightText: 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/net/dsa_core.h>
#include <zephyr/net/dsa_tag.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/ethernet_bridge.h>
#include <zephyr/net/ethernet_bridge_fdb.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/virtual.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define CONDUIT_NODE DT_NODELABEL(conduit)
#define SWITCH_NODE  DT_PATH(switch)
/* A switch without a tag protocol, and its conduit */
#define TAGLESS_CONDUIT_NODE DT_NODELABEL(conduit_tagless)
#define TAGLESS_SWITCH_NODE  DT_PATH(switch_tagless)
/* An Ethernet controller outside of the switches, for a bridge with a port of both */
#define OTHER_NODE DT_NODELABEL(other)

/* The ports of the switch in the devicetree */
#define PORT_USER_FIRST 0
#define PORT_USER_LAST  1
#define PORT_CPU        2

#define FRAME_LEN 100U
#define TAG_LEN   1U

/* Set in the tag of a frame that the switch has not forwarded */
#define TAG_HOST_ONLY BIT(7)

/*
 * Conduit Ethernet controller, which keeps the last frame it was asked to send and the
 * interface of its packet, and counts the frames
 */

struct conduit_data {
	uint8_t frame[NET_ETH_MAX_FRAME_SIZE];
	size_t frame_len;
	struct net_if *iface;
	unsigned int sent;
};

static void conduit_iface_init(struct net_if *iface)
{
	static const uint8_t mac[] = {0x02, 0x00, 0x5e, 0x00, 0x53, 0x01};

	net_if_set_link_addr(iface, mac, sizeof(mac), NET_LINK_ETHERNET);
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
	data->iface = net_pkt_iface(pkt);
	data->sent++;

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

static struct conduit_data conduit_sent;

ETH_NET_DEVICE_DT_DEFINE(CONDUIT_NODE, NULL, NULL, &conduit_sent, NULL, CONFIG_ETH_INIT_PRIORITY,
			 &conduit_api, NET_ETH_MTU);

static struct conduit_data tagless_sent;

ETH_NET_DEVICE_DT_DEFINE(TAGLESS_CONDUIT_NODE, NULL, NULL, &tagless_sent, NULL,
			 CONFIG_ETH_INIT_PRIORITY, &conduit_api, NET_ETH_MTU);

static struct conduit_data other_sent;

ETH_NET_DEVICE_DT_DEFINE(OTHER_NODE, NULL, NULL, &other_sent, NULL, CONFIG_ETH_INIT_PRIORITY,
			 &conduit_api, NET_ETH_MTU);

/*
 * Tag protocol with the number of the port in one byte at the end of the frame. The switch
 * sets TAG_HOST_ONLY in it for a frame that it has not forwarded to its other ports.
 */

static struct net_pkt *test_tag_xmit(struct net_if *iface, struct net_pkt *pkt)
{
	const struct dsa_port_config *cfg = net_if_get_device(iface)->config;
	struct net_buf *buf = net_buf_frag_last(pkt->buffer);

	if (net_buf_tailroom(buf) < TAG_LEN) {
		if (net_pkt_alloc_buffer_raw(pkt, TAG_LEN, K_NO_WAIT) != 0) {
			return NULL;
		}

		buf = net_buf_frag_last(pkt->buffer);
	}

	(void)net_buf_add_u8(buf, (uint8_t)cfg->port_idx);
	net_pkt_cursor_init(pkt);

	return pkt;
}

static struct net_if *test_tag_recv(struct net_if *iface, struct net_pkt *pkt)
{
	const struct ethernet_context *eth_ctx = net_if_l2_data(iface);
	const struct dsa_switch_context *dsa_switch_ctx = eth_ctx->dsa_switch_ctx;
	size_t len = net_pkt_get_len(pkt);
	struct net_if *iface_user;
	uint8_t port = 0;
	bool read = len >= TAG_LEN;
	bool host_only;

	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);
	if (read) {
		read = net_pkt_skip(pkt, len - TAG_LEN) == 0;
	}
	if (read) {
		read = net_pkt_read_u8(pkt, &port) == 0;
	}
	net_pkt_set_overwrite(pkt, false);
	net_pkt_cursor_init(pkt);

	host_only = (port & TAG_HOST_ONLY) != 0;
	port &= ~TAG_HOST_ONLY;

	if (!read || port >= ARRAY_SIZE(dsa_switch_ctx->iface_user)) {
		return NULL;
	}

	iface_user = dsa_switch_ctx->iface_user[port];
	if (iface_user != NULL) {
		(void)net_pkt_remove_tail(pkt, TAG_LEN);
		net_pkt_set_hw_forwarded(pkt, !host_only);
	}

	return iface_user;
}

static DSA_TAG_DEFINE(test, test_tag_recv, test_tag_xmit);

/* Switches without hardware. The private data of a switch is the flag of its setup. */

#define DT_DRV_COMPAT vnd_dsa_switch

static bool switch_is_set_up;
static bool tagless_is_set_up;

static int test_switch_setup(const struct dsa_switch_context *dsa_switch_ctx)
{
	bool *is_set_up = dsa_switch_ctx->prv_data;

	*is_set_up = true;

	return 0;
}

static const struct device *port_dev(uint8_t port);

/* Whether the switch forwards between its ports in a bridge, and the bridge of each port */
static bool switch_offloads_bridge = true;
static struct net_if *switch_port_bridge[CONFIG_DSA_PORT_MAX_COUNT];

/* The ports whose interface is up */
static uint32_t switch_ports_enabled;

/* The state of the ports is kept for the switch with a tag protocol only */
static bool test_switch_port_is_tracked(const struct device *dev)
{
	const struct dsa_port_config *port_config = dev->config;

	return dev == port_dev(port_config->port_idx);
}

static int test_switch_set_config(const struct device *dev, enum ethernet_config_type type,
				  const struct ethernet_config *config)
{
	const struct dsa_port_config *port_config = dev->config;

	if (type != ETHERNET_CONFIG_TYPE_BRIDGE_PORT || !test_switch_port_is_tracked(dev) ||
	    (config->bridge != NULL && !switch_offloads_bridge)) {
		return -ENOTSUP;
	}

	switch_port_bridge[port_config->port_idx] = config->bridge;

	return 0;
}

static enum ethernet_hw_caps test_switch_get_capabilities(const struct device *dev)
{
	ARG_UNUSED(dev);

	return ETHERNET_HW_BRIDGE_OFFLOAD;
}

static int test_switch_port_enable(const struct device *dev)
{
	const struct dsa_port_config *port_config = dev->config;

	if (test_switch_port_is_tracked(dev)) {
		switch_ports_enabled |= BIT(port_config->port_idx);
	}

	return 0;
}

static int test_switch_port_disable(const struct device *dev)
{
	const struct dsa_port_config *port_config = dev->config;

	if (test_switch_port_is_tracked(dev)) {
		switch_ports_enabled &= ~BIT(port_config->port_idx);
	}

	return 0;
}

static const struct dsa_api test_switch_api = {
	.switch_setup = test_switch_setup,
	.get_capabilities = test_switch_get_capabilities,
	.set_config = test_switch_set_config,
	.port_enable = test_switch_port_enable,
	.port_disable = test_switch_port_disable,
};

#define TEST_PORT_INST_INIT(port, n)                                                               \
	static const struct dsa_port_config test_port_##n##_##port##_config = {                    \
		.mcfg = NET_ETH_MAC_DT_CONFIG_INIT(port),                                          \
		.port_idx = DT_REG_ADDR(port),                                                     \
		.phy_dev = DEVICE_DT_GET_OR_NULL(DT_PHANDLE(port, phy_handle)),                    \
		.phy_conn_type = DSA_PORT_PHY_CONN_TYPE(port),                                     \
		.tag = COND_CODE_1(DT_PROP(DT_PARENT(port), tagless), (NULL),                      \
				   (COND_CODE_1(DT_NODE_HAS_PROP(port, ethernet),                  \
						(DSA_TAG_GET(test)), (NULL)))),                    \
		.ethernet_connection = DEVICE_DT_GET_OR_NULL(DT_PHANDLE(port, ethernet)),          \
	};                                                                                         \
	DSA_PORT_INST_INIT(port, n, &test_port_##n##_##port##_config)

#define TEST_SWITCH_INIT(n)                                                                        \
	DSA_SWITCH_INST_INIT(n, &test_switch_api,                                                  \
			     COND_CODE_1(DT_INST_PROP(n, tagless),                                 \
					 (&tagless_is_set_up), (&switch_is_set_up)),               \
			     TEST_PORT_INST_INIT)

DT_INST_FOREACH_STATUS_OKAY(TEST_SWITCH_INIT)

static struct net_if *conduit_iface(void)
{
	return net_if_lookup_by_dev(DEVICE_DT_GET(CONDUIT_NODE));
}

#define TEST_PORT_DEV(node, port, dev)                                                             \
	IF_ENABLED(DT_NODE_HAS_COMPAT(node, zephyr_dsa_port), (                                    \
		if (DT_REG_ADDR(node) == (port)) {                                                 \
			dev = DEVICE_DT_GET(node);                                                 \
		}))

static const struct device *port_dev(uint8_t port)
{
	const struct device *dev = NULL;

	DT_FOREACH_CHILD_STATUS_OKAY_VARGS(SWITCH_NODE, TEST_PORT_DEV, port, dev)

	return dev;
}

static const struct device *tagless_port_dev(uint8_t port)
{
	const struct device *dev = NULL;

	DT_FOREACH_CHILD_STATUS_OKAY_VARGS(TAGLESS_SWITCH_NODE, TEST_PORT_DEV, port, dev)

	return dev;
}

static void fill_frame(uint8_t *frame, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		frame[i] = (uint8_t)i;
	}

	/* A destination address that is not a group address */
	frame[0] = 0x02;
}

static void check_xmit(uint8_t port, size_t len)
{
	static uint8_t frame[NET_ETH_MAX_FRAME_SIZE];
	const struct device *dev = port_dev(port);
	struct net_pkt *pkt;

	zassert_not_null(dev);
	fill_frame(frame, len);

	pkt = net_pkt_alloc_with_buffer(net_if_lookup_by_dev(dev), len, NET_AF_UNSPEC, 0,
					K_NO_WAIT);
	zassert_not_null(pkt);
	zassert_ok(net_pkt_write(pkt, frame, len));

	conduit_sent.frame_len = 0;
	zassert_ok(dsa_xmit(dev, pkt), "frame of %zu bytes not sent", len);

	zassert_equal(conduit_sent.frame_len, len + TAG_LEN, "wrong length for %zu bytes", len);
	zassert_mem_equal(conduit_sent.frame, frame, len);
	zassert_equal(conduit_sent.frame[len], port, "wrong tag for %zu bytes", len);

	/* The packet of the sender is left as it was */
	zassert_equal(net_pkt_get_len(pkt), len);

	net_pkt_unref(pkt);
}

static struct net_pkt *recv_pkt(size_t len, uint8_t tag)
{
	static uint8_t frame[NET_ETH_MAX_FRAME_SIZE];
	struct net_pkt *pkt;

	fill_frame(frame, len);

	pkt = net_pkt_rx_alloc_with_buffer(conduit_iface(), len + TAG_LEN, NET_AF_UNSPEC, 0,
					   K_NO_WAIT);
	zassert_not_null(pkt);
	zassert_ok(net_pkt_write(pkt, frame, len));
	zassert_ok(net_pkt_write_u8(pkt, tag));

	return pkt;
}

ZTEST(net_dsa, test_switch_ports)
{
	struct net_if *conduit = conduit_iface();

	zassert_not_null(conduit);
	zassert_equal(net_eth_get_dsa_port_type(conduit), DSA_CONDUIT_PORT);

	/* The child node that is not a port does not hold up the setup of the switch */
	zassert_true(switch_is_set_up);

	zassert_not_null(dsa_user_get_iface(conduit, PORT_USER_FIRST));
	zassert_not_null(dsa_user_get_iface(conduit, PORT_USER_LAST));
	zassert_is_null(dsa_user_get_iface(conduit, PORT_CPU));
}

/* The switch follows the interface of a port going down and up */
ZTEST(net_dsa, test_port_enable)
{
	struct net_if *iface = dsa_user_get_iface(conduit_iface(), PORT_USER_FIRST);

	zassert_true((switch_ports_enabled & BIT(PORT_USER_FIRST)) != 0U);
	zassert_true((switch_ports_enabled & BIT(PORT_USER_LAST)) != 0U);

	zassert_ok(net_if_down(iface));
	zassert_true((switch_ports_enabled & BIT(PORT_USER_FIRST)) == 0U);
	zassert_true((switch_ports_enabled & BIT(PORT_USER_LAST)) != 0U);

	zassert_ok(net_if_up(iface));
	zassert_true((switch_ports_enabled & BIT(PORT_USER_FIRST)) != 0U);
}

ZTEST(net_dsa, test_port_phy_conn_type)
{
	const struct dsa_port_config *user_config = port_dev(PORT_USER_FIRST)->config;
	const struct dsa_port_config *cpu_config = port_dev(PORT_CPU)->config;

	zassert_equal(user_config->phy_conn_type, DSA_PHY_CONN_TYPE_NONE);
	zassert_equal(cpu_config->phy_conn_type, ETHERNET_PHY_CONN_TYPE_RGMII_ID);
}

ZTEST(net_dsa, test_port_mac_address)
{
	struct net_if *conduit = conduit_iface();
	struct net_linkaddr *conduit_addr = net_if_get_link_addr(conduit);
	struct net_if *first = dsa_user_get_iface(conduit, PORT_USER_FIRST);
	struct net_if *last = dsa_user_get_iface(conduit, PORT_USER_LAST);
	struct net_linkaddr *first_addr = net_if_get_link_addr(first);
	struct net_linkaddr *last_addr = net_if_get_link_addr(last);

	zassert_equal(conduit_addr->len, NET_ETH_ADDR_LEN);

	/* A port with an address of its own keeps it */
	zassert_equal(first_addr->len, NET_ETH_ADDR_LEN);
	zassert_true(net_eth_is_addr_valid((struct net_eth_addr *)first_addr->addr));
	zassert_true(memcmp(first_addr->addr, conduit_addr->addr, NET_ETH_ADDR_LEN) != 0);

	/* A port without one has the address of the conduit, and is up with it */
	zassert_equal(last_addr->len, NET_ETH_ADDR_LEN);
	zassert_mem_equal(last_addr->addr, conduit_addr->addr, NET_ETH_ADDR_LEN);
	zassert_true(net_if_is_admin_up(last));
}

ZTEST(net_dsa, test_xmit)
{
	check_xmit(PORT_USER_FIRST, FRAME_LEN);
	check_xmit(PORT_USER_LAST, FRAME_LEN);
	check_xmit(PORT_USER_LAST, NET_ETH_MAX_FRAME_SIZE - TAG_LEN);
}

ZTEST(net_dsa, test_recv)
{
	struct net_if *conduit = conduit_iface();
	struct net_pkt *pkt = recv_pkt(FRAME_LEN, PORT_USER_LAST);

	zassert_equal(dsa_recv(conduit, pkt), dsa_user_get_iface(conduit, PORT_USER_LAST));
	zassert_equal(net_pkt_get_len(pkt), FRAME_LEN, "tag not removed");
	net_pkt_unref(pkt);

	/* The CPU port has no user interface */
	pkt = recv_pkt(FRAME_LEN, PORT_CPU);
	zassert_is_null(dsa_recv(conduit, pkt));
	net_pkt_unref(pkt);
}

ZTEST(net_dsa, test_recv_stack)
{
	struct net_pkt *pkt = recv_pkt(FRAME_LEN, PORT_USER_FIRST);

	zassert_ok(net_recv_data(conduit_iface(), pkt));
}

/* Without a tag protocol the frames are left as they are, for the conduit to handle */
ZTEST(net_dsa, test_tagless)
{
	static uint8_t frame[FRAME_LEN];
	struct net_if *conduit = net_if_lookup_by_dev(DEVICE_DT_GET(TAGLESS_CONDUIT_NODE));
	const struct device *dev = tagless_port_dev(PORT_USER_FIRST);
	struct net_pkt *pkt;

	zassert_not_null(conduit);
	zassert_not_null(dev);
	zassert_true(tagless_is_set_up);
	zassert_equal(net_eth_get_dsa_port_type(conduit), DSA_CONDUIT_PORT);

	fill_frame(frame, sizeof(frame));
	pkt = net_pkt_alloc_with_buffer(net_if_lookup_by_dev(dev), sizeof(frame), NET_AF_UNSPEC, 0,
					K_NO_WAIT);
	zassert_not_null(pkt);
	zassert_ok(net_pkt_write(pkt, frame, sizeof(frame)));

	/* The conduit is told the user port in the interface of the packet */
	tagless_sent.frame_len = 0;
	zassert_ok(dsa_xmit(dev, pkt));
	zassert_equal(tagless_sent.frame_len, sizeof(frame));
	zassert_mem_equal(tagless_sent.frame, frame, sizeof(frame));
	zassert_equal(tagless_sent.iface, net_if_lookup_by_dev(dev));
	net_pkt_unref(pkt);

	pkt = net_pkt_rx_alloc_with_buffer(conduit, sizeof(frame), NET_AF_UNSPEC, 0, K_NO_WAIT);
	zassert_not_null(pkt);
	zassert_ok(net_pkt_write(pkt, frame, sizeof(frame)));
	zassert_equal(dsa_recv(conduit, pkt), conduit);
	zassert_equal(net_pkt_get_len(pkt), sizeof(frame));
	net_pkt_unref(pkt);
}

ZTEST_SUITE(net_dsa, NULL, NULL, NULL, NULL, NULL);

#if defined(CONFIG_NET_ETHERNET_BRIDGE)

/* Long enough for the RX and TX threads to pass a frame through the bridge */
#define BRIDGE_FORWARD_TIME K_MSEC(100)

/* A station behind the first port of the switch */
static const uint8_t station[] = {0x02, 0x00, 0x5e, 0x00, 0x53, 0x02};

static struct net_if *bridge;

static void find_bridge(struct net_if *iface, void *user_data)
{
	ARG_UNUSED(user_data);

	if (net_if_l2(iface) == &NET_L2_GET_NAME(VIRTUAL) &&
	    (net_virtual_get_iface_capabilities(iface) & VIRTUAL_INTERFACE_BRIDGE) != 0) {
		bridge = iface;
	}
}

static struct net_if *user_iface(uint8_t port)
{
	return dsa_user_get_iface(conduit_iface(), port);
}

static void check_bridge_ports(struct net_if *expected)
{
	zassert_equal(switch_port_bridge[PORT_USER_FIRST], expected);
	zassert_equal(switch_port_bridge[PORT_USER_LAST], expected);
}

/* The two user ports are in a bridge that is up, with a switch that takes the bridge */
static void bridge_before(void *fixture)
{
	ARG_UNUSED(fixture);

	net_if_foreach(find_bridge, NULL);
	zassert_not_null(bridge);

	switch_offloads_bridge = true;

	zassert_ok(eth_bridge_iface_add(bridge, user_iface(PORT_USER_FIRST)));
	zassert_ok(eth_bridge_iface_add(bridge, user_iface(PORT_USER_LAST)));
	zassert_ok(net_if_up(bridge));
}

static void bridge_after(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)net_if_down(bridge);
	(void)eth_bridge_iface_remove(bridge, user_iface(PORT_USER_FIRST));
	(void)eth_bridge_iface_remove(bridge, user_iface(PORT_USER_LAST));
}

/* A frame of the shortest size as an interface receives it, with a tag if it has one */
static struct net_pkt *bridge_recv_pkt(struct net_if *iface, const uint8_t *dst,
				       const uint8_t *src, const uint8_t *tag)
{
	static uint8_t frame[NET_ETH_MINIMAL_FRAME_SIZE];
	size_t tag_len = (tag != NULL) ? TAG_LEN : 0;
	struct net_pkt *pkt;

	fill_frame(frame, sizeof(frame));
	memcpy(frame, dst, NET_ETH_ADDR_LEN);
	memcpy(&frame[NET_ETH_ADDR_LEN], src, NET_ETH_ADDR_LEN);

	pkt = net_pkt_rx_alloc_with_buffer(iface, sizeof(frame) + tag_len, NET_AF_UNSPEC, 0,
					   K_NO_WAIT);
	zassert_not_null(pkt);
	zassert_ok(net_pkt_write(pkt, frame, sizeof(frame)));
	zassert_ok(net_pkt_write(pkt, tag, tag_len));

	return pkt;
}

/*
 * The station sends a broadcast frame, which the switch passes with the given tag. Returns
 * the number of frames the bridge sends for it.
 */
static unsigned int bridge_forwarded_tag(uint8_t tag)
{
	static const uint8_t broadcast[] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
	struct net_pkt *pkt = bridge_recv_pkt(conduit_iface(), broadcast, station, &tag);
	unsigned int sent = conduit_sent.sent;

	conduit_sent.frame_len = 0;
	zassert_ok(net_recv_data(conduit_iface(), pkt));
	k_sleep(BRIDGE_FORWARD_TIME);

	return conduit_sent.sent - sent;
}

/* The same, for a frame that the switch has forwarded to its other ports */
static unsigned int bridge_forwarded(void)
{
	return bridge_forwarded_tag(PORT_USER_FIRST);
}

/* The one frame the bridge has sent to the switch is for the given port */
static void check_sent_to_port(uint8_t port)
{
	zassert_equal(conduit_sent.frame_len, NET_ETH_MINIMAL_FRAME_SIZE + TAG_LEN);
	zassert_equal(conduit_sent.frame[NET_ETH_MINIMAL_FRAME_SIZE], port);
}

/* The switch has forwarded the frame to its other port in the bridge already */
ZTEST(net_dsa_bridge, test_hardware_forwarding)
{
	check_bridge_ports(bridge);
	zassert_equal(bridge_forwarded(), 0);
}

/* The bridge forwards a frame that the switch has passed to the host only */
ZTEST(net_dsa_bridge, test_frame_not_forwarded_in_hardware)
{
	check_bridge_ports(bridge);
	zassert_equal(bridge_forwarded_tag(PORT_USER_FIRST | TAG_HOST_ONLY), 1);
	check_sent_to_port(PORT_USER_LAST);
}

/* A switch that does not take the bridge leaves the forwarding to the software */
ZTEST(net_dsa_bridge, test_software_forwarding)
{
	zassert_ok(net_if_down(bridge));
	switch_offloads_bridge = false;
	zassert_ok(net_if_up(bridge));

	check_bridge_ports(NULL);
	zassert_equal(bridge_forwarded(), 1);
	check_sent_to_port(PORT_USER_LAST);
}

/* The switch does not forward for a bridge that is down */
ZTEST(net_dsa_bridge, test_bridge_down)
{
	zassert_ok(net_if_down(bridge));
	check_bridge_ports(NULL);

	zassert_ok(net_if_up(bridge));
	check_bridge_ports(bridge);
}

/* The switch knows nothing of a static FDB entry, so the bridge forwards while it has one */
ZTEST(net_dsa_bridge, test_static_fdb_entry)
{
	static struct net_eth_addr group = {{0x01, 0x00, 0x5e, 0x00, 0x53, 0x05}};

	if (!IS_ENABLED(CONFIG_NET_ETHERNET_BRIDGE_FDB)) {
		ztest_test_skip();
	}

	zassert_ok(eth_bridge_fdb_add(&group, user_iface(PORT_USER_LAST)));
	check_bridge_ports(NULL);
	zassert_equal(bridge_forwarded(), 1);
	check_sent_to_port(PORT_USER_LAST);

	zassert_ok(eth_bridge_fdb_del(&group, user_iface(PORT_USER_LAST)));
	check_bridge_ports(bridge);
	zassert_equal(bridge_forwarded(), 0);
}

/*
 * The station, which has sent a frame before, gets a frame from a port outside of the
 * switch. Returns the number of frames sent to the switch for it.
 */
static unsigned int bridge_forwarded_from_other(void)
{
	static const uint8_t sender[] = {0x02, 0x00, 0x5e, 0x00, 0x53, 0x06};
	struct net_if *other = net_if_lookup_by_dev(DEVICE_DT_GET(OTHER_NODE));
	struct net_pkt *pkt;
	unsigned int sent;

	zassert_ok(eth_bridge_iface_add(bridge, other));

	(void)bridge_forwarded();

	pkt = bridge_recv_pkt(other, station, sender, NULL);
	sent = conduit_sent.sent;
	zassert_ok(net_recv_data(other, pkt));
	k_sleep(BRIDGE_FORWARD_TIME);
	sent = conduit_sent.sent - sent;

	zassert_ok(eth_bridge_iface_remove(bridge, other));

	return sent;
}

/* The switch learns the stations on its ports, not the bridge: the frame is flooded */
ZTEST(net_dsa_bridge, test_fdb_entry_of_hardware_port)
{
	if (!IS_ENABLED(CONFIG_NET_ETHERNET_BRIDGE_FDB_LEARNING)) {
		ztest_test_skip();
	}

	zassert_equal(bridge_forwarded_from_other(), 2);
}

/* Without a switch that forwards, the FDB has the port of the station */
ZTEST(net_dsa_bridge, test_fdb_entry_of_software_port)
{
	if (!IS_ENABLED(CONFIG_NET_ETHERNET_BRIDGE_FDB_LEARNING)) {
		ztest_test_skip();
	}

	zassert_ok(net_if_down(bridge));
	switch_offloads_bridge = false;
	zassert_ok(net_if_up(bridge));

	zassert_equal(bridge_forwarded_from_other(), 1);
	check_sent_to_port(PORT_USER_FIRST);
}

/* The switch is told when a port leaves the bridge */
ZTEST(net_dsa_bridge, test_port_removed)
{
	zassert_ok(eth_bridge_iface_remove(bridge, user_iface(PORT_USER_LAST)));
	zassert_equal(switch_port_bridge[PORT_USER_FIRST], bridge);
	zassert_is_null(switch_port_bridge[PORT_USER_LAST]);
}

ZTEST_SUITE(net_dsa_bridge, NULL, NULL, bridge_before, bridge_after, NULL);

#endif /* CONFIG_NET_ETHERNET_BRIDGE */
